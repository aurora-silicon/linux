// SPDX-License-Identifier: GPL-2.0-only

//! Stage A controlled same-driver warm firmware restart across true deep sleep (S2R).
//!
//! Keeps `drm_aurora` pinned (`retain_module`, `suppress_bind_attrs`) and never drops live pins
//! or forces unload. Initially scoped to J773g (T8132 / G16G single-ASC), gated on an explicit
//! privileged one-shot arm, strict zero-client / zero-quarantine quiescence, and affirmative
//! physical-wake evidence (`pm_resume_via_firmware()` plus boot-object resume counter advance).

use kernel::prelude::*;

/// Point-in-time quiescence snapshot required before arming or committing a Stage A restart.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct StageAQuiescence {
    pub(crate) open_files: u32,
    pub(crate) live_vms: u32,
    pub(crate) active_kicks: u32,
    pub(crate) quarantined_classic_comp: u32,
    pub(crate) quarantined_classic_render: u32,
    pub(crate) quarantined_sksm_comp: u32,
    pub(crate) quarantined_sksm_render: u32,
    pub(crate) held_kills: u32,
    pub(crate) address_space_leaked: bool,
    pub(crate) recovery_active: bool,
    pub(crate) healthy: bool,
    pub(crate) stopped: bool,
}

impl StageAQuiescence {
    /// Total quarantined pipes/graphs and held kills across all firmware pools.
    #[inline]
    pub(crate) const fn quarantined_total(&self) -> u32 {
        self.quarantined_classic_comp
            + self.quarantined_classic_render
            + self.quarantined_sksm_comp
            + self.quarantined_sksm_render
            + self.held_kills
    }

    /// True only when zero clients, zero VMs, zero active/quarantined work, no leaked address
    /// spaces, no active recovery, and live healthy firmware are confirmed.
    #[inline]
    pub(crate) const fn is_quiescent(&self) -> bool {
        self.open_files == 0
            && self.live_vms == 0
            && self.active_kicks == 0
            && self.quarantined_total() == 0
            && !self.address_space_leaked
            && !self.recovery_active
            && self.healthy
            && !self.stopped
    }
}

/// Device-owned Stage A controlled-restart state machine.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum StageAState {
    /// Normal operation: client opens allowed, unarmed firmware sleep refused.
    Running,
    /// Privileged one-shot restart armed; new client opens refused until cancel or S2R completion.
    Armed {
        generation: u64,
        pre_resume_count: u64,
    },
    /// `.prepare` verified quiescence and registered the commit-time stop hook.
    Quiesced {
        generation: u64,
        pre_resume_count: u64,
    },
    /// Commit-time stop ran; dark wake deferred restart until a full physical resume.
    Stopped {
        generation: u64,
        pre_resume_count: u64,
    },
    /// Physical wake verified; warm RTKit restart + ASC RUN handshake in flight.
    Restarting { generation: u64 },
    /// Uncertain stop or failed wake/handshake: admission stays closed and module stays pinned.
    FailedPinned { reason: &'static str },
}

/// Outcome returned by [`StageAController::begin_prepare`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PrepareAction {
    /// Non-firmware sleep (`s2idle`) while unarmed: leave firmware running and hold genpd.
    SkipNonFirmware,
    /// Armed firmware-driven sleep verified quiescent: register commit-time stop.
    ArmCommitStop { generation: u64 },
    /// Already parked from a dark wake: keep GFX lowered for the next sleep.
    KeepParked,
}

/// Outcome returned by [`StageAController::on_complete`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CompleteAction {
    /// No Stage A suspend was active.
    Noop,
    /// Suspend aborted before commit-time stop ran: firmware stayed alive, restore `Running`.
    AbortedBeforeStop,
    /// Commit-time stop ran, but wake is a dark wake: stay parked without restarting yet.
    DeferDarkWake,
    /// Commit-time stop ran, but physical wake evidence is missing or commit stop failed: pin.
    PinFailed { reason: &'static str },
    /// Verified physical S2R wake after clean commit stop: perform warm RTKit restart.
    WarmRestart { generation: u64 },
}

/// Pure state-machine controller synchronized under a lock on [`crate::fw::Firmware`].
#[derive(Clone, Copy, Debug)]
pub(crate) struct StageAController {
    state: StageAState,
    next_generation: u64,
    restart_count: u64,
    epoch: u64,
    last_outcome: &'static str,
}

impl StageAController {
    pub(crate) const fn new() -> Self {
        Self {
            state: StageAState::Running,
            next_generation: 1,
            restart_count: 0,
            epoch: 0,
            last_outcome: "init",
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    #[inline]
    pub(crate) const fn state(&self) -> StageAState {
        self.state
    }

    #[inline]
    pub(crate) const fn state_name(&self) -> &'static str {
        match self.state {
            StageAState::Running => "running",
            StageAState::Armed { .. } => "armed",
            StageAState::Quiesced { .. } => "quiesced",
            StageAState::Stopped { .. } => "stopped",
            StageAState::Restarting { .. } => "restarting",
            StageAState::FailedPinned { .. } => "failed_pinned",
        }
    }

    #[inline]
    pub(crate) const fn restart_count(&self) -> u64 {
        self.restart_count
    }

    #[inline]
    pub(crate) const fn epoch(&self) -> u64 {
        self.epoch
    }

    #[inline]
    pub(crate) const fn last_outcome(&self) -> &'static str {
        self.last_outcome
    }

    /// True only while normal DRM client admission is open.
    #[inline]
    pub(crate) const fn allows_open(&self) -> bool {
        matches!(self.state, StageAState::Running)
    }

    /// True while firmware remains live past `suspend_noirq` and its genpd must be held on.
    #[inline]
    pub(crate) const fn holds_genpd_noirq(&self, via_firmware: bool) -> bool {
        if !via_firmware {
            return true;
        }
        matches!(self.state, StageAState::Quiesced { .. })
    }

    /// Arm a one-shot controlled restart across the next genuine deep sleep.
    pub(crate) fn arm(
        &mut self,
        supported: bool,
        q: StageAQuiescence,
        cur_resume_count: u64,
    ) -> Result<u64> {
        if !supported {
            return Err(EOPNOTSUPP);
        }
        if !matches!(self.state, StageAState::Running) || !q.is_quiescent() {
            return Err(EBUSY);
        }
        let generation = self.next_generation;
        self.next_generation = self.next_generation.wrapping_add(1).max(1);
        self.state = StageAState::Armed {
            generation,
            pre_resume_count: cur_resume_count,
        };
        self.last_outcome = "armed";
        Ok(generation)
    }

    /// Cancel an armed restart before `.prepare` begins. Idempotent in `Running`.
    pub(crate) fn cancel(&mut self) -> Result {
        match self.state {
            StageAState::Running => Ok(()),
            StageAState::Armed { .. } => {
                self.state = StageAState::Running;
                self.last_outcome = "cancelled";
                Ok(())
            }
            StageAState::Quiesced { .. }
            | StageAState::Stopped { .. }
            | StageAState::Restarting { .. }
            | StageAState::FailedPinned { .. } => Err(EBUSY),
        }
    }

    /// Called from `.prepare`: enforce true deep sleep and zero-client quiescence.
    pub(crate) fn begin_prepare(
        &mut self,
        via_firmware: bool,
        q: StageAQuiescence,
        cur_resume_count: u64,
    ) -> Result<PrepareAction> {
        match self.state {
            StageAState::Running => {
                if !via_firmware {
                    Ok(PrepareAction::SkipNonFirmware)
                } else {
                    /* Unarmed firmware-driven sleep is refused so live firmware is never cut. */
                    self.last_outcome = "refused_unarmed";
                    Err(EBUSY)
                }
            }
            StageAState::Armed { generation, .. } => {
                if !via_firmware {
                    /* Armed Stage A requires genuine firmware S2R, never s2idle. */
                    self.last_outcome = "refused_s2idle";
                    return Err(EBUSY);
                }
                if !q.is_quiescent() {
                    self.last_outcome = "refused_busy";
                    return Err(EBUSY);
                }
                self.state = StageAState::Quiesced {
                    generation,
                    pre_resume_count: cur_resume_count,
                };
                self.last_outcome = "quiesced";
                Ok(PrepareAction::ArmCommitStop { generation })
            }
            StageAState::Stopped { generation, .. } => {
                if via_firmware {
                    // A previous dark wake cannot vouch for the next sleep.
                    self.state = StageAState::Stopped {
                        generation,
                        pre_resume_count: cur_resume_count,
                    };
                    Ok(PrepareAction::KeepParked)
                } else {
                    Err(EBUSY)
                }
            }
            StageAState::Quiesced { .. }
            | StageAState::Restarting { .. }
            | StageAState::FailedPinned { .. } => Err(EBUSY),
        }
    }

    /// Roll back `Quiesced -> Armed` if registering the commit-time stop hook failed in `.prepare`.
    pub(crate) fn abort_prepare_before_commit(&mut self) {
        if let StageAState::Quiesced {
            generation,
            pre_resume_count,
        } = self.state
        {
            self.state = StageAState::Armed {
                generation,
                pre_resume_count,
            };
            self.last_outcome = "prepare_failed";
        }
    }

    /// Called from `.complete` (or post-dark-wake completion) with commit-stop and wake evidence.
    pub(crate) fn on_complete(
        &mut self,
        commit_ran: bool,
        commit_ok: bool,
        resumed_via_firmware: bool,
        post_resume_count: u64,
        dark_wake: bool,
    ) -> CompleteAction {
        let (generation, pre_resume_count, already_stopped) = match self.state {
            StageAState::Quiesced {
                generation,
                pre_resume_count,
            } => (generation, pre_resume_count, false),
            StageAState::Stopped {
                generation,
                pre_resume_count,
            } => (generation, pre_resume_count, true),
            _ => return CompleteAction::Noop,
        };

        let stopped = already_stopped || commit_ran;
        if !stopped {
            /* Sleep aborted before the commit-time stop ran: firmware was never stopped. */
            self.state = StageAState::Running;
            self.last_outcome = "aborted_before_stop";
            return CompleteAction::AbortedBeforeStop;
        }

        if !already_stopped && !commit_ok {
            let reason = "commit_stop_failed";
            self.state = StageAState::FailedPinned { reason };
            self.last_outcome = reason;
            return CompleteAction::PinFailed { reason };
        }

        if dark_wake {
            self.state = StageAState::Stopped {
                generation,
                pre_resume_count,
            };
            self.last_outcome = "dark_wake_parked";
            return CompleteAction::DeferDarkWake;
        }

        if !resumed_via_firmware || post_resume_count <= pre_resume_count {
            let reason = "no_physical_wake";
            self.state = StageAState::FailedPinned { reason };
            self.last_outcome = reason;
            return CompleteAction::PinFailed { reason };
        }

        self.state = StageAState::Restarting { generation };
        self.last_outcome = "restarting";
        CompleteAction::WarmRestart { generation }
    }

    /// Complete the warm firmware restart attempt.
    pub(crate) fn finish_restart(&mut self, ok: bool) {
        if !matches!(self.state, StageAState::Restarting { .. }) {
            return;
        }
        if ok {
            self.restart_count = self.restart_count.saturating_add(1);
            self.epoch = self.epoch.saturating_add(1);
            self.state = StageAState::Running;
            self.last_outcome = "restarted";
        } else {
            let reason = "warm_restart_failed";
            self.state = StageAState::FailedPinned { reason };
            self.last_outcome = reason;
        }
    }
}
