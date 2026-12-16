// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! M4 firmware-initiated same-boot recovery.
//!
//! FirmwareData+0x4fb0 follows 1 -> host 2 -> firmware 3 -> host 0. At phase
//! 1 every affected snapshot identity is resolved to retained published work,
//! and unfinished TA TPC storage is cleared, before acknowledging 2. Generation
//! must remain unchanged through phase 3.
//!
//! A host deadline that expires without this protocol is logged with the stalled stage and
//! watched for [`logic::STALL_GRACE_NS`]. If the stage has not moved and the firmware has not
//! started a recovery by then, the host asks the firmware to end the first-published stalled
//! client's work the way G15 does: the Globals context-store request divisor of that stage
//! (fragment +0x24, compute +0x1c) is set to 1 and Globals imported, publication frozen. Only a
//! retirement of those flights, or a firmware recovery, ends the request within
//! [`logic::REQUEST_BUDGET_NS`]; the divisor is then restored and imported before anything is
//! published. Otherwise the backend fail-stops and retains published owners.

pub(crate) mod logic;
mod seams;

use kernel::{
    bindings, device,
    prelude::*,
    sync::Arc,
    time::{ClockSource, Monotonic},
};

use crate::g17::status::VmStatus;
use logic::{RecoveryAction, Retirement, SnapshotEntry};

use super::fw::channels::DevCtl;
use super::job::{Completions, Job};
use super::regs::wmb;
use super::{params, Firmware};

/// S1, the lowest powered row of the firmware DVFS table, as the Globals p-state selectors
/// express it (hundredths of a state). The host starts the firmware there too.
const FLOOR_SELECTOR: u32 = 100;

/// Monotonic time, ns.
pub(crate) fn now_ns() -> u64 {
    <Monotonic as ClockSource>::ktime_get() as u64
}

fn poll_sleep() {
    // SAFETY: Recovery runs under the sleepable device mutex, never a spinlock.
    unsafe { bindings::usleep_range_state(20, 50, bindings::TASK_UNINTERRUPTIBLE) };
}

fn barrier() {
    crate::mem::sync();
}

/// Queue completion once while preserving the job if allocation fails.
pub(crate) fn push_completion(done: &mut Completions, job: &Arc<Job>, result: Result) {
    if let Err(error) = result {
        job.latch_failure(error);
    }
    done.push(job, result);
}

const _: () = assert!(logic::RETIRED_COMPUTE_PIPES == super::hw::sizes::COMPUTE_PIPES);
const _: () = assert!(logic::RETIRED_RENDER_PAIRS == super::hw::sizes::RENDER_PAIRS);

pub(crate) struct Recovery {
    /// Render host deadlines, ordinary and long-job ([`logic::Deadlines`]).
    pub(crate) deadlines: logic::Deadlines,
    /// Per-compute-pipe host deadlines, ordinary and long-job, so progress on one pipe
    /// cannot mask a stalled flight on another compute pipe.
    pub(crate) compute_deadlines: [logic::Deadlines; super::hw::sizes::COMPUTE_PIPES],
    /// Render long-command warning deadline; diagnostic only.
    warning_deadline_ns: [u64; 2],
    /// Per-compute-pipe long-command warning deadlines; diagnostic only.
    compute_warning_deadline_ns: [u64; super::hw::sizes::COMPUTE_PIPES],
    pub(crate) long_commands: u64,
    pub(crate) publication_wait_deadline: Option<u64>,
    /// Recently retired compute pipe and TA/FS stamps, heap-boxed off the probe stack.
    pub(crate) last_retired: KBox<logic::RetiredStamps>,
    /// Queue engine order: render, compute. A quarantined/exhausted class stays offline.
    pub(crate) unavailable: [Option<Error>; 2],
    pub(crate) errors_seen: u32,
    pub(crate) statistics_seen: u32,
    pub(crate) receipt_fault: bool,
    pub(crate) failed: Option<Error>,
    pub(crate) recoveries: u64,
    pub(crate) hang_kills: u64,
    /// Affected job fences failed even though every normal owner receipt arrived.
    pub(crate) affected_full_receipts: u64,
    /// Passed aborts whose private storage was quarantined instead of retired.
    pub(crate) aborted_receipts: u64,
    window_ns: u64,
    window_count: u32,
    running: bool,
    pub(crate) fwlog_remaining: usize,
    /// The host deadline expired without firmware recovery at this time; the host watches the
    /// stall for [`logic::STALL_GRACE_NS`] before it asks the firmware to end the work.
    stall_since: Option<u64>,
    /// An armed host request ([`Firmware::host_request_arm`]).
    request: Option<HostRequest>,
}

/// A Globals divisor the host set to 1 to ask the firmware to end stalled work.
#[derive(Copy, Clone)]
struct HostRequest {
    /// The stalled stage and which of its divisors ([`logic::Stuck::requests`]) this is.
    stuck: logic::Stuck,
    step: usize,
    /// The remapped Globals offset and the value it held.
    offset: usize,
    saved: u32,
    armed_ns: u64,
    /// The firmware was told to keep the GPU powered for the request, so the restore can
    /// always be imported; idle power-off is permitted again after the restore.
    power_held: bool,
}

impl Recovery {
    pub(crate) fn new() -> Result<Self> {
        let mut retired = KBox::<logic::RetiredStamps>::new_uninit(GFP_KERNEL)?;
        logic::RetiredStamps::init_zero(&mut *retired);
        // SAFETY: `init_zero` initialized the entire `RetiredStamps` in place.
        let last_retired = unsafe { retired.assume_init() };
        Ok(Self {
            deadlines: logic::Deadlines::EXPIRED,
            compute_deadlines: [logic::Deadlines::EXPIRED; super::hw::sizes::COMPUTE_PIPES],
            warning_deadline_ns: [u64::MAX; 2],
            compute_warning_deadline_ns: [u64::MAX; super::hw::sizes::COMPUTE_PIPES],
            long_commands: 0,
            publication_wait_deadline: None,
            last_retired,
            unavailable: [None; 2],
            errors_seen: 0,
            statistics_seen: 0,
            receipt_fault: false,
            failed: None,
            recoveries: 0,
            hang_kills: 0,
            affected_full_receipts: 0,
            aborted_receipts: 0,
            window_ns: 0,
            window_count: 0,
            running: false,
            fwlog_remaining: super::channel::RECOVERY_FWLOG_CAP,
            stall_since: None,
            request: None,
        })
    }

    pub(crate) fn failed(&self) -> Option<Error> {
        self.failed
    }

    pub(crate) fn needs_repoll(&self) -> bool {
        self.running || self.request.is_some()
    }

    /// A host request is armed: its outcome is checked on every pass, flights or not.
    pub(crate) fn request_armed(&self) -> bool {
        self.request.is_some()
    }
}

impl Firmware {
    pub(crate) fn dev(&self) -> &device::Device {
        &self.pools.dev
    }

    pub(crate) fn renew_render_deadline(&mut self) {
        let now = now_ns();
        let renewed = logic::Deadlines::renew(now, params::deadline_ms(), 0);
        self.recovery.deadlines.any = renewed.any;
        self.recovery.deadlines.long_any = renewed.long_any;
        self.recovery.warning_deadline_ns[super::command::RENDER] =
            now.saturating_add(5_000_000_000);
    }

    pub(crate) fn renew_compute_pipe_deadline(&mut self, pipe: usize) {
        let pipe = pipe.min(super::hw::sizes::COMPUTE_PIPES - 1);
        let now = now_ns();
        let renewed = logic::Deadlines::renew(now, 0, params::compute_deadline_ms());
        self.recovery.compute_deadlines[pipe].compute = renewed.compute;
        self.recovery.compute_deadlines[pipe].long_compute = renewed.long_compute;
        self.recovery.compute_warning_deadline_ns[pipe] = now.saturating_add(5_000_000_000);
    }

    pub(crate) fn renew_compute_deadline(&mut self) {
        for pipe in 0..super::hw::sizes::COMPUTE_PIPES {
            self.renew_compute_pipe_deadline(pipe);
        }
    }

    pub(crate) fn renew_deadlines(&mut self) {
        self.renew_render_deadline();
        self.renew_compute_deadline();
    }

    fn new_recovery(&self) -> bool {
        self.events.errors != self.recovery.errors_seen
            || self.events.recovery_statistics != self.recovery.statistics_seen
    }

    pub(crate) fn recovery_pending(&self) -> Result<bool> {
        Ok(self.recovery.running
            || self.new_recovery()
            || self.firmware_r32(self.init.firmware_data().phase)? != 0)
    }

    pub(crate) fn recovery_idle(&self) -> Result<bool> {
        Ok(!self.recovery_pending()?)
    }

    pub(crate) fn recovery_counts(&self) -> (u64, u64) {
        (self.recovery.recoveries, self.recovery.hang_kills)
    }

    /// A full hardware receipt still fails an explicitly affected job. Merely
    /// suspect work can complete normally; the poll owner separately proves an
    /// abort before retiring it without a full receipt.
    pub(crate) fn retire_outcome_at(&mut self, index: usize, receipt: Retirement) -> Result {
        let flight = self.engine.flights.get(index);
        // The host asked the firmware to end it: a hang, whatever the receipt says.
        if flight.is_some_and(|flight| flight.host_request) {
            return Err(ETIMEDOUT);
        }
        let affected = flight.is_some_and(|flight| flight.doomed);
        if receipt.job_failed(affected) {
            Err(EIO)
        } else {
            Ok(())
        }
    }

    /// Protocol errors and transport loss always retain uncertain owners. A deadline without a
    /// firmware recovery notification is watched, then answered with a host request (module
    /// documentation); owners are released only on a receipt or a firmware recovery.
    #[inline(never)]
    pub(crate) fn check_hangs(&mut self, done: &mut Completions) -> Result {
        if let Some(error) = self.recovery.failed {
            return Err(error);
        }
        let fault = core::mem::take(&mut self.recovery.receipt_fault);
        if let Some(error) = self.transport_error() {
            self.fail_stop(error, done);
            return Err(error);
        }
        if self.recovery_pending()? {
            if !params::recovery() {
                self.fail_stop(EIO, done);
                return Err(EIO);
            }
            if let Some(since) = self.recovery.stall_since.take() {
                dev_warn!(
                    self.dev(),
                    "G16: firmware recovery started {} ms after the host deadline{}\n",
                    logic::ms_since(now_ns(), since),
                    if self.recovery.request.is_some() {
                        ", with a host request armed"
                    } else {
                        ""
                    }
                );
            }
            if let Err(error) = self.recover() {
                self.fail_stop(error, done);
                return Err(error);
            }
            // The recovery answered a host request: restore the divisor before publishing.
            if let Err(error) = self.host_request_disarm() {
                dev_err!(
                    self.dev(),
                    "G16: host request not restored after recovery ({:?}): fail-stop\n",
                    error
                );
                self.fail_stop(error, done);
                return Err(error);
            }
            return Ok(());
        }
        if fault {
            self.fail_stop(EIO, done);
            return Err(EIO);
        }
        if let Some(request) = self.recovery.request {
            return self.host_request_outcome(request, done);
        }
        if self.engine.flights.is_empty() {
            if let Some(since) = self.recovery.stall_since.take() {
                dev_warn!(
                    self.dev(),
                    "G16: stalled work retired {} ms after the host deadline; no action taken\n",
                    logic::ms_since(now_ns(), since)
                );
            }
        } else {
            const CP: usize = super::hw::sizes::COMPUTE_PIPES;
            self.progress();
            let now = now_ns();
            let mut has_render = false;
            let mut has_long_render = false;
            let mut has_compute = [false; CP];
            let mut has_long_compute = [false; CP];
            for flight in &self.engine.flights {
                if flight.renders != 0 {
                    has_render = true;
                    if flight.job.long() {
                        has_long_render = true;
                    }
                }
                if flight.computes != 0 {
                    let p = (flight.compute_pipe as usize).min(CP - 1);
                    if !has_compute[p] {
                        has_compute[p] = true;
                        has_long_compute[p] = flight.job.long();
                    }
                }
            }
            if has_render
                && logic::expired(
                    now,
                    self.recovery.warning_deadline_ns[super::command::RENDER],
                )
            {
                self.recovery.warning_deadline_ns[super::command::RENDER] = u64::MAX;
                self.recovery.long_commands = self.recovery.long_commands.saturating_add(1);
                dev_warn!(
                    self.dev(),
                    "M4 GPU render command has no completion-stamp progress for 5s; execution may still be active\n"
                );
            }
            let mut compute_expired = false;
            for p in 0..CP {
                if !has_compute[p] {
                    continue;
                }
                if logic::expired(now, self.recovery.compute_warning_deadline_ns[p]) {
                    self.recovery.compute_warning_deadline_ns[p] = u64::MAX;
                    self.recovery.long_commands = self.recovery.long_commands.saturating_add(1);
                    dev_warn!(
                        self.dev(),
                        "M4 GPU compute pipe {} command has no completion-stamp progress for 5s; execution may still be active\n",
                        p
                    );
                }
                let pipe_deadline = self.recovery.compute_deadlines[p]
                    .select(true, has_long_compute[p]);
                if logic::expired(now, pipe_deadline) {
                    compute_expired = true;
                }
            }
            // Ray traversal and AS builds: every flight of such a job (`Job::long`).
            let render_deadline = self.recovery.deadlines.select(false, has_long_render);
            if !((has_render && logic::expired(now, render_deadline)) || compute_expired) {
                if let Some(since) = self.recovery.stall_since.take() {
                    dev_warn!(
                        self.dev(),
                        "G16: stalled work moved again {} ms after the host deadline; no action taken\n",
                        logic::ms_since(now, since)
                    );
                }
                return Ok(());
            }
            match self.recovery.stall_since {
                None => {
                    dev_err!(
                        self.dev(),
                        "M4 GPU administrative command deadline exceeded without firmware recovery; watching it for {} ms before asking the firmware to end it\n",
                        logic::STALL_GRACE_NS / 1_000_000
                    );
                    self.log_stall(now);
                    self.recovery.stall_since = Some(now);
                }
                Some(since) if !logic::expired(now, since.saturating_add(logic::STALL_GRACE_NS)) => {}
                Some(_) => {
                    self.log_stall(now);
                    if let Err(error) = self.host_request_arm(now) {
                        dev_err!(
                            self.dev(),
                            "G16: no host request ({:?}); retaining owners and fail-stop (not proof of quiescence)\n",
                            error
                        );
                        self.fail_stop(ETIMEDOUT, done);
                        return Err(ETIMEDOUT);
                    }
                }
            }
        }
        Ok(())
    }

    /// The oldest flight of every render pair and compute pipe whose stage stamps are
    /// unfinished: its index in `engine.flights` and the stage.
    fn stalled_flights(
        &self,
    ) -> [Option<(usize, logic::Stuck)>; super::hw::sizes::RENDER_PAIRS + super::hw::sizes::COMPUTE_PIPES]
    {
        use super::hw::sizes;
        let mut out = [None; sizes::RENDER_PAIRS + sizes::COMPUTE_PIPES];
        let flights = &self.engine.flights;
        for pair in 0..sizes::RENDER_PAIRS {
            let Some(index) = flights
                .iter()
                .position(|f| f.renders != 0 && f.render_pair as usize == pair)
            else {
                continue;
            };
            let f = &flights[index];
            let r = &self.graph.render[pair];
            let (Ok(ta), Ok(fs)) = (r.fw_stamp[0].r32(0), r.user_stamp[1].r32(0)) else {
                continue;
            };
            let stuck = logic::Stuck::render(
                ta,
                f.ta_target,
                self.engine.ta_target[pair],
                fs,
                f.fs_target,
                self.engine.fs_target[pair],
            );
            if stuck != logic::Stuck::Receipt {
                out[pair] = Some((index, stuck));
            }
        }
        for pipe in 0..sizes::COMPUTE_PIPES {
            let Some(index) = flights
                .iter()
                .position(|f| f.computes != 0 && f.compute_pipe as usize == pipe)
            else {
                continue;
            };
            let f = &flights[index];
            let Ok(stamp) = self.graph.compute[pipe].user_stamp.r32(0) else {
                continue;
            };
            let stuck = logic::Stuck::compute(stamp, f.target, self.engine.target[pipe]);
            if stuck != logic::Stuck::Receipt {
                out[sizes::RENDER_PAIRS + pipe] = Some((index, stuck));
            }
        }
        out
    }

    /// Asks the firmware to end the stalled work of the client whose stalled flight was
    /// published first, the way G15 does: a Globals context-store request divisor of its stage
    /// ([`logic::Stuck::requests`]) is set to 1 and Globals imported. Publication stays frozen
    /// until [`Self::host_request_outcome`]. Only that client's stalled flights are marked; they
    /// fail with ETIMEDOUT whatever receipt they retire with, and only a receipt or a firmware
    /// recovery retires them. `Err` leaves the caller to fail-stop.
    fn host_request_arm(&mut self, now: u64) -> Result {
        let stalled = self.stalled_flights();
        let Some((first, stuck)) = stalled
            .iter()
            .flatten()
            .copied()
            .min_by_key(|&(index, _)| self.engine.flights[index].published_ns)
        else {
            // Every stamp reached: no stage to end, only a receipt missing.
            return Err(ENOENT);
        };
        let &at = stuck.requests().first().ok_or(ENOENT)?;
        // The stalled work keeps the GPU powered now; keep it powered until the restore is
        // imported, or the firmware may power it down after the work ends and the restore
        // could not be posted (the control generation register is a GPU register).
        let power_held = self.session.idle_power_off();
        if power_held {
            match self.idle_power_policy(false) {
                // The firmware halted for its own recovery: the next pass answers that. Its
                // Globals import permits idle power-off again.
                Err(error) if error == EBUSY => {
                    let _ = self.idle_power_word(true);
                    dev_warn!(
                        self.dev(),
                        "G16: firmware halted while the host prepared its request\n"
                    );
                    return Ok(());
                }
                result => result?,
            }
        }
        let status = self.engine.flights[first].job.vm.status.clone();
        let mut marked = 0u32;
        for &(index, _) in stalled.iter().flatten() {
            let f = &mut self.engine.flights[index];
            if Arc::ptr_eq(&f.job.vm.status, &status) {
                f.host_request = true;
                f.doomed = true;
                // An abort is accepted only with the passed-abort gates of a recovery suspect.
                f.recovery_suspect = true;
                f.recovery_started_ns = now;
                marked += 1;
            }
        }
        self.engine.frozen = true;
        let (comm, pid) = status.client();
        dev_warn!(
            self.dev(),
            "G16: asking the firmware to end {} stalled flight(s) of {}[{}] ({})\n",
            marked,
            comm,
            pid,
            stuck.describe()
        );
        self.host_request_post(stuck, 0, at, now, power_held)
    }

    /// Writes 1 to the request divisor at (25G83) Globals `at` and posts the import without
    /// waiting (the firmware may halt before it consumes it), recording what to restore.
    fn host_request_post(
        &mut self,
        stuck: logic::Stuck,
        step: usize,
        at: usize,
        now: u64,
        power_held: bool,
    ) -> Result {
        let offset =
            super::fw::initdata::remap(self.init.layout.globals, at, 4).map_err(|()| EINVAL)?;
        let globals = self.init.globals.clone().ok_or(ENODEV)?;
        let saved = globals.r32(offset)?;
        globals.w32(offset, 1)?;
        wmb();
        self.recovery.request = Some(HostRequest {
            stuck,
            step,
            offset,
            saved,
            armed_ns: now,
            power_held,
        });
        let import = self.init.abi.devctl().import_globals;
        let posted = self.devctl(&DevCtl::op(import), false);
        dev_warn!(
            self.dev(),
            "G16: host request {}: Globals +{:#x} {} -> 1, import {:?}\n",
            step + 1,
            offset,
            saved,
            posted
        );
        posted
    }

    /// The outcome of an armed host request: its flights retired (the client loses its device,
    /// everyone else continues once the divisor is restored), the budget ran out (the next
    /// divisor of the stage, else fail-stop), or neither yet. A firmware recovery is answered by
    /// [`Self::check_hangs`] first.
    fn host_request_outcome(&mut self, request: HostRequest, done: &mut Completions) -> Result {
        let now = now_ns();
        if !self.engine.flights.iter().any(|f| f.host_request) {
            self.recovery.hang_kills += 1;
            dev_warn!(
                self.dev(),
                "G16: the firmware ended the stalled work {} ms after host request {}; only its client loses the device\n",
                logic::ms_since(now, request.armed_ns),
                request.step + 1
            );
            if let Err(error) = self.host_request_disarm() {
                dev_err!(
                    self.dev(),
                    "G16: host request not restored ({:?}): fail-stop\n",
                    error
                );
                self.fail_stop(error, done);
                return Err(error);
            }
            self.recovery.stall_since = None;
            self.renew_deadlines();
            return Ok(());
        }
        if !logic::expired(now, request.armed_ns.saturating_add(logic::REQUEST_BUDGET_NS)) {
            return Ok(());
        }
        dev_err!(
            self.dev(),
            "G16: host request {} (Globals +{:#x} = 1) ended nothing in {} ms\n",
            request.step + 1,
            request.offset,
            logic::REQUEST_BUDGET_NS / 1_000_000
        );
        self.log_stall(now);
        let next = request.stuck.requests().get(request.step + 1).copied();
        let escalated = match next {
            Some(at) => self.host_request_restore(&request).and_then(|()| {
                self.host_request_post(request.stuck, request.step + 1, at, now, request.power_held)
            }),
            None => Err(ETIMEDOUT),
        };
        if let Err(error) = escalated {
            dev_err!(
                self.dev(),
                "G16: no further host request ({:?}); retaining owners and fail-stop (not proof of quiescence)\n",
                error
            );
            self.fail_stop(ETIMEDOUT, done);
            return Err(ETIMEDOUT);
        }
        Ok(())
    }

    /// Writes back a request's saved divisor and waits for the firmware to import it. EAGAIN
    /// (the GPU powered down, without the power hold) is retried within the request budget.
    fn host_request_restore(&mut self, request: &HostRequest) -> Result {
        let globals = self.init.globals.clone().ok_or(ENODEV)?;
        globals.w32(request.offset, request.saved)?;
        wmb();
        let import = self.init.abi.devctl().import_globals;
        let start = now_ns();
        loop {
            match self.devctl(&DevCtl::op(import), true) {
                Err(error)
                    if error == EAGAIN
                        && !logic::expired(
                            now_ns(),
                            start.saturating_add(logic::REQUEST_BUDGET_NS),
                        ) =>
                {
                    poll_sleep()
                }
                result => return result,
            }
        }
    }

    /// Restores an armed host request's divisor (waited import) and the idle power policy,
    /// then lets publication resume.
    fn host_request_disarm(&mut self) -> Result {
        let Some(request) = self.recovery.request else {
            return Ok(());
        };
        self.host_request_restore(&request)?;
        // Idle power-off again, as at boot. A failure costs only power, as after a sleep.
        let policy = if request.power_held {
            self.idle_power_policy(true)
        } else {
            Ok(())
        };
        dev_warn!(
            self.dev(),
            "G16: host request restored: Globals +{:#x} = {}, idle power-off {:?}\n",
            request.offset,
            request.saved,
            policy
        );
        self.recovery.request = None;
        self.engine.frozen = false;
        Ok(())
    }

    /// The boot power policy's two halves, as boot sends them: the Globals word a firmware
    /// import reads, then the waited control. `false` wakes the GPU and holds it powered.
    fn idle_power_policy(&mut self, allow: bool) -> Result {
        self.idle_power_word(allow)?;
        self.devctl(&DevCtl::idle_power_off(allow), true)
    }

    /// The Globals idle power-off word alone, followed by a write barrier.
    fn idle_power_word(&self, allow: bool) -> Result {
        let at = super::fw::initdata::remap(
            self.init.layout.globals,
            super::fw::initdata::GLOBALS_IDLE_POWER_OFF,
            4,
        )
        .map_err(|()| EINVAL)?;
        self.init
            .globals
            .as_ref()
            .ok_or(ENODEV)?
            .w32(at, u32::from(allow))?;
        wmb();
        Ok(())
    }

    /// Names the stalled stage before a deadline fail-stop: the firmware's recovery state, and
    /// for the oldest flight of every busy render pair and compute pipe its stage stamps against
    /// its targets, the work-queue cursors, its PB words and how long ago that stage last
    /// signalled. Reads shared memory and, while the GPU is powered, the engine status
    /// registers; writes nothing the firmware reads. Then prints the firmware log records the
    /// firmware still holds, within the recovery log budget.
    #[cold]
    #[inline(never)]
    fn log_stall(&mut self, now: u64) {
        use super::fw::graph::qstate;
        use super::hw::sizes;
        const BAD: u32 = 0xdead_beef;
        let rd = |o: &super::object::FwObject, at: usize| o.r32(at).unwrap_or(BAD);
        let data = self.init.firmware_data();
        let (busy, fault) = match self.session.engine_state() {
            Ok(Some(state)) => (state.busy as i64, state.fault() as i64),
            // Powered down (no register read) or unreadable.
            Ok(None) => (-1, -1),
            Err(_) => (-2, -2),
        };
        dev_err!(
            self.dev(),
            "G16: stall: firmware phase {} generation {:#x} busy {} fault {:#x}; errors {} (answered {}), recovery statistics {} (answered {}), channel errors {}, recoveries {}; {} flights, {} pending, {} long commands\n",
            self.firmware_r32(data.phase).unwrap_or(BAD),
            self.firmware_generation().unwrap_or(u64::MAX),
            busy,
            fault,
            self.events.errors,
            self.recovery.errors_seen,
            self.events.recovery_statistics,
            self.recovery.statistics_seen,
            self.events.channel_errors,
            self.recovery.recoveries,
            self.engine.flights.len(),
            self.engine.pending.len(),
            self.recovery.long_commands
        );
        for pair in 0..sizes::RENDER_PAIRS {
            let Some(f) = self
                .engine
                .flights
                .iter()
                .find(|f| f.renders != 0 && f.render_pair as usize == pair)
            else {
                continue;
            };
            let r = &self.graph.render[pair];
            let ta = rd(&r.fw_stamp[0], 0);
            let fs = rd(&r.user_stamp[1], 0);
            let stuck = logic::Stuck::render(
                ta,
                f.ta_target,
                self.engine.ta_target[pair],
                fs,
                f.fs_target,
                self.engine.fs_target[pair],
            );
            let (comm, pid) = f.job.vm.status.client();
            let (ring0, ring1, counter) = f
                .pb
                .as_ref()
                .map_or((BAD, BAD, u64::MAX), |pb| pb.stall_words());
            dev_err!(
                self.dev(),
                "G16: stall: render pair {}: {}; client {}[{}] ctx {} renders {} published {} ms ago{}{}; TA {:#x}/{:#x} last event {} ms ago, queue done {} read {} write {} start {} end {}; FS {:#x}/{:#x} last event {} ms ago, queue done {} read {} write {} start {} end {}; PB slot {} heap {} blocks ring {}/{} counter {}\n",
                pair,
                stuck.describe(),
                comm,
                pid,
                f.job.vm.slot,
                f.renders,
                logic::ms_since(now, f.published_ns),
                if f.doomed { ", doomed" } else { "" },
                if f.recovery_suspect { ", recovery suspect" } else { "" },
                ta,
                f.ta_target,
                logic::ms_since(now, self.events.event_ns[sizes::render_stage(pair, 0)]),
                rd(&r.qstate[0], qstate::DONE),
                rd(&r.qstate[0], qstate::READ),
                rd(&r.qstate[0], qstate::WRITE),
                f.ta_start,
                f.ta_head,
                fs,
                f.fs_target,
                logic::ms_since(now, self.events.event_ns[sizes::render_stage(pair, 1)]),
                rd(&r.qstate[1], qstate::DONE),
                rd(&r.qstate[1], qstate::READ),
                rd(&r.qstate[1], qstate::WRITE),
                f.fs_start,
                f.fs_head,
                f.pb_slot,
                f.pb.as_ref().map_or(0, |pb| pb.heap_blocks()),
                ring0,
                ring1,
                counter
            );
            let members = (f.renders as usize).min(f.r_ta_stamp.len());
            for m in 0..members {
                dev_err!(
                    self.dev(),
                    "G16: stall:   render {} of {}: TA target {:#x}, FS target {:#x}\n",
                    m,
                    members,
                    f.r_ta_stamp[m],
                    f.r_fs_stamp[m]
                );
            }
        }
        for pipe in 0..sizes::COMPUTE_PIPES {
            let Some(f) = self
                .engine
                .flights
                .iter()
                .find(|f| f.computes != 0 && f.compute_pipe as usize == pipe)
            else {
                continue;
            };
            let g = &self.graph.compute[pipe];
            let stamp = rd(&g.user_stamp, 0);
            let stuck = logic::Stuck::compute(stamp, f.target, self.engine.target[pipe]);
            let (comm, pid) = f.job.vm.status.client();
            let members = (f.computes as usize).min(f.cwait.len());
            let fs_waits = f.cwait[..members].iter().filter(|&&w| w != 0).count();
            dev_err!(
                self.dev(),
                "G16: stall: compute pipe {}: {}; client {}[{}] ctx {} computes {} ({} wait on a fragment stamp) published {} ms ago{}{}; stamp {:#x} fw {:#x} target {:#x} last event {} ms ago, queue done {} read {} write {} start {} end {}\n",
                pipe,
                stuck.describe(),
                comm,
                pid,
                f.job.vm.slot,
                f.computes,
                fs_waits,
                logic::ms_since(now, f.published_ns),
                if f.doomed { ", doomed" } else { "" },
                if f.recovery_suspect { ", recovery suspect" } else { "" },
                stamp,
                rd(&g.fw_stamp, 0),
                f.target,
                logic::ms_since(now, self.events.event_ns[2 + pipe]),
                rd(&g.qstate, qstate::DONE),
                rd(&g.qstate, qstate::READ),
                rd(&g.qstate, qstate::WRITE),
                f.c_start,
                f.head
            );
        }
        // The deadline path normally drains the log rings silently; keep what the firmware
        // logged about the stall.
        let dev = self.session.dev.clone();
        let _ = self
            .channels
            .drain_auxiliary_rings_with_log(&dev, Some(&mut self.recovery.fwlog_remaining));
    }

    /// Class-local exhaustion is terminal until reboot but does not fault a healthy VM or
    /// disable the other hardware class. Publish it once, including a userspace notification.
    pub(crate) fn mark_class_unavailable(&mut self, class: usize, error: Error) {
        let Some(state) = self.recovery.unavailable.get_mut(class) else {
            return;
        };
        if state.is_some() {
            return;
        }
        *state = Some(error);
        let name = if class == super::command::COMPUTE {
            "compute"
        } else {
            "render"
        };
        dev_err!(self.dev(), "G16: {} class unavailable until reboot ({:?}); retained owners cannot be recycled safely\n", name, error);
        if let Some(shared) = &self.engine.shared {
            shared
                .wedged
                .store(true, core::sync::atomic::Ordering::Release);
        }
    }

    pub(crate) fn fail_stop(&mut self, error: Error, done: &mut Completions) {
        // Put an armed request's divisor back in memory; nothing is imported or published again.
        if let Some(request) = self.recovery.request.take() {
            if let Some(globals) = self.init.globals.as_ref() {
                let _ = globals.w32(request.offset, request.saved);
                wmb();
            }
        }
        self.recovery.stall_since = None;
        if self.recovery.failed.is_none() {
            self.recovery.failed = Some(error);
            self.floor_power(error);
        }
        self.engine.frozen = true;
        self.engine.coalesce_deadline_ns = 0;
        self.events.grow.clear();
        self.fail_flights(error, done);
        self.fail_all_vms(EIO);
        let pending = core::mem::take(&mut self.engine.pending);
        for job in pending.iter() {
            push_completion(done, job, Err(EIO));
            if self.job_partly_published(job) {
                self.retain(job);
            }
        }
    }

    /// A failed device must not stay at its last performance request: the J773g idled at 98 C
    /// after a fail-stop, against 83 C with the GPU idle. The Globals ceiling selectors are
    /// host-owned (`service_power` writes them at runtime and stops after a failure): drop them
    /// to S1 and log the one fail-stop summary. Nothing firmware-owned is touched, and no GPU
    /// register is read.
    fn floor_power(&mut self, error: Error) {
        let before = self.power.effective;
        let selectors = self.init.layout.pstate_selectors;
        let mut ok = 0usize;
        let mut failed = 0usize;
        if let Some(globals) = self.init.globals.as_ref() {
            // Write every selector without short-circuiting so a single write error cannot
            // leave the remaining selectors unfloored.
            for offset in selectors {
                match globals.w32(offset, FLOOR_SELECTOR) {
                    Ok(()) => ok += 1,
                    Err(write_err) => {
                        failed += 1;
                        dev_err!(
                            self.dev(),
                            "G16: fail-stop: failed to floor Globals +{:#x}: {:?}\n",
                            offset,
                            write_err
                        );
                    }
                }
            }
        }
        if ok != 0 {
            wmb();
        }
        let all_floored = ok == selectors.len() && failed == 0;
        if all_floored {
            self.power.effective = 1;
        }
        let outcome = if all_floored {
            "S1"
        } else if ok != 0 {
            "partial S1"
        } else {
            "unchanged (Globals unwritable)"
        };
        dev_err!(
            self.dev(),
            "G16: fail-stop ({:?}): host ceiling S{} -> {} ({}/{} selectors written), temperature {} mC\n",
            error,
            before,
            outcome,
            ok,
            selectors.len(),
            self.power.temperature_mc
        );
    }

    /// Flights own firmware-visible resources and slot claims. Failed-stop
    /// flights are retained whole, never released to the free slot lists.
    pub(crate) fn fail_flights(&mut self, error: Error, done: &mut Completions) {
        let flights = core::mem::take(&mut self.engine.flights);
        // A failed device never publishes again: release the memory floor now.
        self.power.release_clpc_now();
        for flight in flights.iter() {
            for job in Iterator::chain(core::iter::once(&flight.job), flight.group.iter()) {
                push_completion(done, job, Err(error));
                self.retain(job);
            }
        }
        core::mem::forget(flights);
    }

    pub(crate) fn retain(&mut self, job: &Arc<Job>) {
        if self
            .engine
            .retained
            .iter()
            .any(|kept| Arc::ptr_eq(kept, job))
        {
            return;
        }
        if self.engine.retained.push(job.clone(), GFP_NOWAIT).is_err() {
            core::mem::forget(job.clone());
        }
    }

    fn firmware_r32(&self, offset: usize) -> Result<u32> {
        self.init.control.as_ref().ok_or(ENODEV)?.r32(offset)
    }

    fn firmware_w32(&self, offset: usize, value: u32) -> Result {
        self.init.control.as_ref().ok_or(ENODEV)?.w32(offset, value)
    }

    fn firmware_generation(&self) -> Result<u64> {
        // The firmware is stopped while its published generation is consumed.
        let generation = self.init.firmware_data().generation;
        let lo = self.firmware_r32(generation)?;
        let hi = self.firmware_r32(generation + 4)?;
        Ok(u64::from(lo) | (u64::from(hi) << 32))
    }

    /// Resolve the snapshot while the firmware is stopped. A missing retained
    /// owner prevents acknowledgement: its failure cannot safely be attributed.
    ///
    /// Returns `true` when every guilty VM found by the snapshot or latched fault
    /// ASID accepted the restart within its per-VM restart budget
    /// ([`VmStatus::charge_restart`]). Unattributed restarts and VMs over budget
    /// return `false` so the caller counts them against the device-wide storm window.
    fn mark_recovery(
        &mut self,
        stage: [u32; super::hw::sizes::STAGES],
        event: u32,
        asid: Option<u32>,
    ) -> Result<bool> {
        let data = self.init.firmware_data();
        let mut guilty: [Option<Arc<VmStatus>>; super::hw::sizes::FLIGHTS] =
            [const { None }; super::hw::sizes::FLIGHTS];
        let mut guilty_count = 0usize;
        let mut overflow = false;
        let mut push_guilty = |status: Arc<VmStatus>| {
            if guilty[..guilty_count]
                .iter()
                .flatten()
                .any(|known| Arc::ptr_eq(known, &status))
            {
                return;
            }
            if let Some(slot) = guilty.get_mut(guilty_count) {
                *slot = Some(status);
                guilty_count += 1;
            } else {
                overflow = true;
            }
        };
        for i in 0..data.snapshot_entries {
            let offset = data.snapshot + i * 8;
            let flags = self.firmware_r32(offset)?;
            let target = self.firmware_r32(offset + 4)?;
            let Some(entry) = SnapshotEntry::decode(flags, target) else {
                break;
            };
            if let Some(status) =
                self.recovery_prepare(entry.flags, entry.event, entry.target, stage)?
            {
                push_guilty(status);
            }
        }
        self.recovery_prepare_suspects(stage, event, asid, &mut push_guilty)?;
        // Poison each guilty VM before releasing the firmware from phase 1 so it
        // publishes nothing new, then charge the restart against its in-flight work.
        let charged = !overflow
            && logic::charge_guilty(&guilty[..guilty_count], |slot| {
                let Some(status) = slot.as_ref() else {
                    return false;
                };
                status.note_recovery_guilty();
                status.record(EIO);
                let held = self
                    .engine
                    .flights
                    .iter()
                    .filter(|f| Arc::ptr_eq(&f.job.vm.status, status))
                    .fold(0u32, |acc, f| {
                        acc.saturating_add(f.renders.saturating_add(f.computes).max(1))
                    });
                status.charge_restart(held)
            });
        Ok(charged)
    }

    /// Decodes and logs every non-zero fault bank captured while firmware is halted in phase 1,
    /// together with whether the faulting context matches any in-flight flight or open VM.
    #[inline(never)]
    fn log_recovery_faults(&self, scan: Option<&super::regs::FaultScan>, event: u32) {
        let Some(scan) = scan else {
            dev_warn!(
                self.dev(),
                "G16: fault_scan: GPU powered down (event={:#x}, flights={})\n",
                event,
                self.engine.flights.len()
            );
            return;
        };
        let mut nonzero = 0usize;
        for entry in scan.entries() {
            if entry.status == 0 {
                continue;
            }
            nonzero += 1;
            self.log_fault(entry);
            let ctx = ((entry.status >> 17) & 0x3f) as u32;
            let flight_matches = self
                .engine
                .flights
                .iter()
                .filter(|f| f.job.vm.slot == ctx)
                .count();
            let live_vm = self.vms.find_by_slot(ctx);
            dev_warn!(
                self.dev(),
                "G16: fault bank {} attribution: busy={} saved_bank={} ctx={} flight_matches={} live_vm={:?} event={:#x} flights={}\n",
                entry.bank,
                scan.busy,
                scan.saved_bank,
                ctx,
                flight_matches,
                live_vm,
                event,
                self.engine.flights.len()
            );
        }
        if nonzero == 0 {
            dev_warn!(
                self.dev(),
                "G16: fault_scan: all {} scanned banks zero (busy={}, saved_bank={}, event={:#x}, flights={})\n",
                scan.banks().len(),
                scan.busy,
                scan.saved_bank,
                event,
                self.engine.flights.len()
            );
        }
    }

    fn recover(&mut self) -> Result {
        struct RecoveringGuard(Option<Arc<super::Shared>>);
        impl Drop for RecoveringGuard {
            fn drop(&mut self) {
                if let Some(shared) = &self.0 {
                    shared
                        .recovering
                        .store(false, core::sync::atomic::Ordering::Release);
                }
            }
        }
        if let Some(shared) = &self.engine.shared {
            shared
                .recovering
                .store(true, core::sync::atomic::Ordering::Release);
        }
        let _recovering = RecoveringGuard(self.engine.shared.clone());
        let start = self.events.recovery_started_ns.unwrap_or_else(now_ns);
        self.recovery.running = true;
        self.engine.frozen = true;
        let deadline = start.saturating_add(logic::RECOVERY_BUDGET_NS);
        let mut answered = false;
        let mut generation = 0;
        let mut last_phase = 0;
        loop {
            if let Some(error) = self.transport_error() {
                return Err(error);
            }
            let now = now_ns();
            if logic::expired(now, deadline) {
                let _ = self.drain_auxiliary_rings();
                // Which side stalled, and whether tiling or fragment work was left behind.
                let stage = self
                    .recovery_snapshot()
                    .unwrap_or([0; super::hw::sizes::STAGES]);
                dev_err!(
                    self.dev(),
                    "M4 GPU recovery exceeded 1000 ms: {} (phase {}, {} flights)\n",
                    logic::Stall::of(last_phase, answered).describe(),
                    last_phase,
                    self.engine.flights.len()
                );
                for pair in 0..super::hw::sizes::RENDER_PAIRS {
                    dev_err!(
                        self.dev(),
                        "M4 GPU recovery: render pair {} TA {:#x}/{:#x}, FS {:#x}/{:#x}\n",
                        pair,
                        stage[super::hw::sizes::render_stage(pair, 0)],
                        self.engine.ta_target[pair],
                        stage[super::hw::sizes::render_stage(pair, 1)],
                        self.engine.fs_target[pair]
                    );
                }
                return Err(ETIMEDOUT);
            }
            let phase = self.firmware_r32(self.init.firmware_data().phase)?;
            last_phase = phase;
            let current_generation = if phase == 1 || phase == 3 {
                self.firmware_generation()?
            } else {
                generation
            };
            match logic::action(phase, answered, current_generation == generation) {
                RecoveryAction::MarkAndAcknowledge => {
                    // Give the corresponding event up to 50 ms to arrive;
                    // statistics alone can still initiate a real phase-1 halt.
                    let have_event = self.events.errors != self.recovery.errors_seen;
                    if !have_event && now.saturating_sub(start) <= logic::EVENT_WAIT_NS {
                        self.drain_rings()?;
                        poll_sleep();
                        continue;
                    }
                    generation = current_generation;
                    let event = if have_event {
                        let event = self.events.last_error.ok_or(super::boot::eproto())?;
                        if event.generation().wrapping_add(1) != generation {
                            dev_err!(self.dev(), "M4 recovery event generation mismatch\n");
                            return Err(super::boot::eproto());
                        }
                        event.slot as u32
                    } else {
                        u32::MAX
                    };
                    // Firmware is now halted in phase 1: invalidate bound PB state and
                    // force a full scrub on the next claim of every compute and render slot,
                    // then capture stage frontiers and fault-bank state before answering 2
                    // (firmware may force stage targets while aborting work, and fault_scan
                    // writes the fault-bank selector so it must not run against active FW).
                    self.pools.invalidate();
                    self.slots.invalidate_scrub();
                    self.slots.restart_compute_uma();
                    self.events.grow.clear();
                    let stage = self.recovery_snapshot()?;
                    // Powered down, the GPU holds no fault to read.
                    let scan = self.session.fault_scan()?;
                    self.log_recovery_faults(scan.as_ref(), event);
                    let _ = self.drain_auxiliary_rings();
                    // A scan has no ordering between latched faults. If the banks
                    // disagree, use only the independent stage snapshot for guilt.
                    let asid = scan.as_ref().and_then(|scan| {
                        let context = |status: u64| ((status >> 17) & 0x3f) as u32;
                        let first = context(scan.first_latched()?.status);
                        if scan.entries().any(|entry| {
                            entry.status & 1 != 0 && context(entry.status) != first
                        }) {
                            dev_warn!(self.dev(), "G16: conflicting fault bank contexts\n");
                            return None;
                        }
                        (first != 0).then_some(first)
                    });
                    let charged = self.mark_recovery(stage, event, asid)?;
                    if !logic::admit_restart(
                        charged,
                        now,
                        &mut self.recovery.window_ns,
                        &mut self.recovery.window_count,
                    ) {
                        dev_err!(self.dev(), "M4 GPU recovery storm: fail-stop\n");
                        return Err(EIO);
                    }
                    // Snapshot reads and all TPC repairs precede acknowledgement.
                    barrier();
                    self.firmware_w32(self.init.firmware_data().phase, 2)?;
                    barrier();
                    answered = true;
                }
                RecoveryAction::Resume => {
                    let _ = self.drain_auxiliary_rings();
                    barrier();
                    self.firmware_w32(self.init.firmware_data().phase, 0)?;
                    barrier();
                    self.recovery.recoveries += 1;
                    self.recovery.errors_seen = self.events.errors;
                    self.recovery.statistics_seen = self.events.recovery_statistics;
                    self.events.recovery_started_ns = None;
                    self.recovery.running = false;
                    self.recovery.fwlog_remaining = super::channel::RECOVERY_FWLOG_CAP;
                    self.engine.frozen = false;
                    self.renew_deadlines();
                    dev_warn!(
                        self.dev(),
                        "M4 GPU recovery generation {} resumed\n",
                        generation
                    );
                    return Ok(());
                }
                RecoveryAction::ProtocolError => {
                    dev_err!(
                        self.dev(),
                        "M4 recovery invalid phase {} (answered={})\n",
                        phase,
                        answered
                    );
                    return Err(super::boot::eproto());
                }
                RecoveryAction::Wait => {
                    if logic::phantom_phase0(
                        phase,
                        answered,
                        self.engine.flights.is_empty(),
                        now.saturating_sub(start),
                    ) {
                        let _ = self.drain_auxiliary_rings();
                        self.recovery.errors_seen = self.events.errors;
                        self.recovery.statistics_seen = self.events.recovery_statistics;
                        self.events.recovery_started_ns = None;
                        self.recovery.running = false;
                        self.recovery.fwlog_remaining = super::channel::RECOVERY_FWLOG_CAP;
                        self.engine.frozen = false;
                        dev_warn!(
                            self.dev(),
                            "M4 GPU idle recovery notification cleared without phase 1\n"
                        );
                        return Ok(());
                    }
                }
            }
            self.drain_rings()?;
            poll_sleep();
        }
    }
}
