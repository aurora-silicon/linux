// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! SEP bring-up settle state machine, two-phase `complete_attach` transition,
//! and trusted-key readiness checks (`check_trusted_ready` /
//! `wait_for_trusted_ready`).

use kernel::{
    prelude::*,
    sync::{
        atomic::{Acquire, Relaxed, Release},
        Arc, CondVarTimeoutResult,
    },
    time, workqueue,
};

use crate::{
    bio, diag, module_parameters, pnon, proto, ready, ready::Bringup as _, shim, stac, store,
    trusted, xart_guard, xart_store, SepData, PHASE_ATTACH, PHASE_EXCHANGE, PHASE_READY,
    SETTLE_WORK_ID,
};

const SETTLE_MS: time::Msecs = 200;
const FIRST_RESPONSE_MS: time::Msecs = 3000;

// How long the bring-up waits for the key store to be advertised, and a
// caller outside key_construction_mutex (sysfs `complete_attach`,
// `/dev/sep-key`) for the bring-up to end. Both waits end on the event itself
// (the EP_SKS advertisement, `trusted_ready`), so a healthy boot never waits
// this long; on expiry the key store counts as absent and callers get an
// error. The bring-up wait counts quiet time since the last message from the
// enclave and the caller wait starts when the caller asks, so neither counts
// time before probe. Across 545 J700 boots, probe to key store open took
// 1.448-1.466 s, root or initrd load alike; a key store seen "43 s after boot"
// was a late module load: https://github.com/aurora-silicon/linux/issues/2323.
const EXCHANGE_TIMEOUT_MS: time::Msecs = 15000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SettleAction {
    Advance,
    Wait(time::Msecs),
}

/// Decide whether `PHASE_ATTACH` has been quiet long enough to advance or how
/// many milliseconds remain.
///
/// Waits up to `first_response_ms` from `phase_start_ns` for the first
/// endpoint to be advertised (boot acks count as RX traffic, not endpoints),
/// then waits until `quiet_ms` of mailbox silence has elapsed since the most
/// recent RX message (or phase start if none arrived).
fn attach_settle_action(
    phase_start_ns: u64,
    last_rx_ns: u64,
    now_ns: u64,
    has_endpoint: bool,
    quiet_ms: time::Msecs,
    first_response_ms: time::Msecs,
) -> SettleAction {
    let start_ns = if phase_start_ns == 0 {
        now_ns
    } else {
        phase_start_ns
    };
    let quiet_ref = last_rx_ns.max(start_ns);
    let quiet_elapsed_ms = now_ns.saturating_sub(quiet_ref) / 1_000_000;

    if !has_endpoint {
        let wait_elapsed_ms = now_ns.saturating_sub(start_ns) / 1_000_000;
        if wait_elapsed_ms < u64::from(first_response_ms) {
            let rem = u64::from(first_response_ms) - wait_elapsed_ms;
            let delay = rem.min(u64::from(quiet_ms)).max(1) as time::Msecs;
            return SettleAction::Wait(delay);
        }
    }

    if quiet_elapsed_ms >= u64::from(quiet_ms) {
        SettleAction::Advance
    } else {
        let rem = (u64::from(quiet_ms) - quiet_elapsed_ms).max(1) as time::Msecs;
        SettleAction::Wait(rem)
    }
}

/// Decide whether `PHASE_EXCHANGE` has been quiet long enough to advance or
/// how many milliseconds remain.
///
/// Waits for `quiet_ms` of mailbox silence since the most recent RX message
/// (or phase start), and while `EP_SKS` has not yet been advertised keeps
/// waiting until mailbox quiet time reaches `exchange_timeout_ms`.
fn exchange_settle_action(
    phase_start_ns: u64,
    last_rx_ns: u64,
    now_ns: u64,
    has_sks: bool,
    quiet_ms: time::Msecs,
    exchange_timeout_ms: time::Msecs,
) -> SettleAction {
    let start_ns = if phase_start_ns == 0 {
        now_ns
    } else {
        phase_start_ns
    };
    let quiet_ref = last_rx_ns.max(start_ns);
    let quiet_elapsed_ms = now_ns.saturating_sub(quiet_ref) / 1_000_000;

    if quiet_elapsed_ms < u64::from(quiet_ms) {
        let rem = (u64::from(quiet_ms) - quiet_elapsed_ms).max(1) as time::Msecs;
        return SettleAction::Wait(rem);
    }

    if !has_sks && quiet_elapsed_ms < u64::from(exchange_timeout_ms) {
        let rem = u64::from(exchange_timeout_ms) - quiet_elapsed_ms;
        let delay = rem.min(u64::from(quiet_ms)).max(1) as time::Msecs;
        return SettleAction::Wait(delay);
    }

    SettleAction::Advance
}

/// Run the post-discovery startup steps in strict order:
/// 1. `stac` online report (OOL registration + `POWER_STATE_ONLINE`)
/// 2. `pnon` boot-policy digest read (OOL registration + `OP_READ_BLESSED_DIGEST`)
/// 3. `xars` availability record
/// 4. Publish `PHASE_READY` (waking `aurora-sep-load` and SKS callers)
/// 5. Arm the `PHASE_READY` settle timer (`hwrng` survey)
///
/// Running `stac` and `pnon` before publishing `PHASE_READY` removes the
/// boot-time overlap between their control/OOL traffic and `aurora-sep-load`'s
/// first key-store requests, and keeps a 2 s `pnon` timeout off the global
/// `key_construction_mutex` (https://github.com/aurora-silicon/linux/issues/7193).
fn finish_exchange_with(
    stac_online: impl FnOnce(),
    pnon_digest: impl FnOnce(),
    xars_attach: impl FnOnce(),
    publish_ready: impl FnOnce(),
    arm_hwrng: impl FnOnce(),
) {
    stac_online();
    pnon_digest();
    xars_attach();
    publish_ready();
    arm_hwrng();
}

impl SepData {
    fn arm_settle_after(this: &Arc<SepData>, delay_ms: time::Msecs) {
        if this.shutting_down.load(Relaxed) {
            return;
        }
        let delay = time::msecs_to_jiffies(delay_ms).max(1);
        let _ = workqueue::system_dfl()
            .enqueue_delayed::<Arc<SepData>, SETTLE_WORK_ID>(this.clone(), delay);
    }

    pub(crate) fn arm_settle(this: &Arc<SepData>) {
        Self::arm_settle_after(this, SETTLE_MS);
    }

    pub(crate) fn settle_tick(this: &Arc<SepData>) {
        match this.phase.load(Relaxed) {
            PHASE_ATTACH => Self::tick_attach(this),
            PHASE_EXCHANGE => Self::tick_exchange(this),
            PHASE_READY => Self::tick_ready(this),
            _ => {}
        }
    }

    fn tick_attach(this: &Arc<SepData>) {
        let phase_start_ns = this.settle_start_ns.load(Acquire);
        let has_endpoint = this.endpoint_count() > 0;
        let last_rx_ns = this.last_rx_ns.load(Acquire);
        let now_ns = shim::monotonic_ns();

        // HW: the SEP takes ~265 ms to answer a warm registration, and on the
        // cold-boot path J316s starts discovery ~370 ms after the IMG4 ack.
        // The boot acks count as traffic, so wait for the first endpoint, not
        // the first message, or a quiet gap after IMG4 ends the attach early.
        if let SettleAction::Wait(delay_ms) = attach_settle_action(
            phase_start_ns,
            last_rx_ns,
            now_ns,
            has_endpoint,
            SETTLE_MS,
            FIRST_RESPONSE_MS,
        ) {
            Self::arm_settle_after(this, delay_ms);
            return;
        }

        let now = this.rx_count.load(Relaxed);
        if !has_endpoint {
            dev_err_ratelimited!(
                this.dev,
                "attach: {} messages received but no endpoint advertised; xART and key store cannot run\n",
                now
            );
            diag::attach(false);
            this.finalize_failed_bringup_endpoints();
            ready::publish(&**this, false, false, || {});
            return;
        }
        dev_dbg!(
            this.dev,
            "attach: {} endpoints advertised in {} messages\n",
            this.endpoint_count(),
            now
        );
        diag::attach(true);

        this.prepare_os_uuid();

        this.control_survey();

        if let Err(e) = this.register_ool(&this.ool_xarm) {
            dev_err_ratelimited!(
                this.dev,
                "xarm: out-of-line buffer registration failed ({:?}); the persistent-state exchange cannot run\n",
                e
            );
            this.finalize_failed_bringup_endpoints();
            ready::publish(&**this, false, false, || {});
            return;
        }

        this.settle_start_ns.store(shim::monotonic_ns(), Release);
        this.phase.store(PHASE_EXCHANGE, Relaxed);
        this.release_deferred_query();
        Self::arm_settle(this);
    }

    fn tick_exchange(this: &Arc<SepData>) {
        let phase_start_ns = this.settle_start_ns.load(Acquire);
        let has_sks = this.endpoint_present(proto::EP_SKS);
        let last_rx_ns = this.last_rx_ns.load(Acquire);
        let now_ns = shim::monotonic_ns();

        // The endpoint ladder climbs 7 -> 11 (sbio, scrd) -> 12 (the key
        // store, EP 0x12). The SEP can advertise the key store a beat after it
        // falls briefly quiet following scrd, so treating any count past the
        // pre-exchange baseline as "done" races that last step and strands the
        // boot at 11 endpoints with no key store. Wait through quiescence until
        // the key store itself is advertised, bounded by the same
        // EXCHANGE_TIMEOUT_MS. A boot that already has it exits immediately, so
        // healthy boots are unaffected; this also drops the hardcoded endpoint
        // count, which is not portable across SoCs.
        if let SettleAction::Wait(delay_ms) = exchange_settle_action(
            phase_start_ns,
            last_rx_ns,
            now_ns,
            has_sks,
            SETTLE_MS,
            EXCHANGE_TIMEOUT_MS,
        ) {
            Self::arm_settle_after(this, delay_ms);
            return;
        }

        let keystore_only = this.keystore_only.load(Relaxed);
        let keystore_open = if keystore_only {
            this.run_keystore_bringup()
        } else {
            this.run_bringup()
        };
        // Attach-only endpoints: checked and sent nothing (`sse` and `hibe`
        // send nothing at boot on macOS; `skdl` has no Linux receipt or
        // Apple Pay/FairPlay consumer; `srep` has no Linux consumer). Reported before and after the
        // `PHASE_READY` store, see `ready`. Complete the `stac` online report
        // and the `pnon` boot-policy digest read before publishing `PHASE_READY`
        // so their OOL registrations and first requests never overlap with
        // `aurora-sep-load`'s key-store traffic or `tick_ready()`'s `hwrng`
        // survey.
        finish_exchange_with(
            || this.run_stac_online(),
            || this.run_pnon_digest(),
            || this.xars_attach(),
            || {
                ready::publish(&**this, keystore_open, keystore_only, || {});
                diag::log_summary(&this.dev);
            },
            || Self::arm_settle(this),
        );
    }

    /// Finalizes per-endpoint diagnostics when bring-up ends early (no
    /// endpoints advertised or `xarm` OOL registration failed) so sysfs does
    /// not stay in `"pending"` for the rest of the boot.
    fn finalize_failed_bringup_endpoints(&self) {
        diag::stac(if self.endpoint_present(stac::EP_STAC) {
            diag::Stac::Failed
        } else {
            diag::Stac::Absent
        });
        diag::pnon(
            if self.endpoint_present(pnon::EP_PNON) {
                diag::Pnon::Failed
            } else {
                diag::Pnon::Absent
            },
            None,
        );
        self.attach_idle_endpoints();
    }

    /// Completes the original attach without sending a second registration.
    pub(crate) fn complete_attach(&self) -> Result<()> {
        self.attach_phase.lock().complete(|| self.finish_attach())
    }

    fn finish_attach(&self) -> Result<()> {
        self.wait_for_trusted_ready()?;

        // Wait out a cached-keybag consumer before enabling persistent writes.
        // All opens below resolve against PID 1's current (real) root.
        let mut cached = self.identity_keybag.lock();
        let mut host = store::Store::open()?;
        let index = bio::IdentityIndex::load(&mut host)?;
        let mut store = self.store.lock();
        // Drop the read-only block handle before reopening the owner writable,
        // preserving enclave-delivered reads so xart_guard's setup window still
        // sees pre-Linux lockers read during initrd bring-up. Failure leaves a
        // usable read-only store when it can be reopened.
        let prior_reads = match store.take() {
            Some(mut existing) => existing.take_delivered_reads(),
            None => xart_guard::DeliveredReads::new(),
        };
        let reopened = (|| {
            let mut new = xart_store::Store::open_owner(
                true,
                module_parameters::xart_start_sector.value(),
            )?;
            if new.writes_enabled() {
                if let Some(level) = xart_guard::level(
                    module_parameters::xart_guard.value(),
                    self.profile.xart_guard,
                ) {
                    new.set_guard(level)?;
                }
            }
            new.replay_delivered_reads(&prior_reads);
            Ok(new)
        })();
        let new = match reopened {
            Ok(new) => new,
            Err(e) => {
                let mut ro = xart_store::Store::open_owner(
                    false,
                    module_parameters::xart_start_sector.value(),
                )
                .ok();
                if let Some(ro_store) = ro.as_mut() {
                    ro_store.replay_delivered_reads(&prior_reads);
                }
                *store = ro;
                // xars_attach() reads the store under its lock: release it first.
                drop(store);
                // diag/xart must not keep reading "enabled" (keystore_only=2
                // without a guard opened the store writable at probe).
                diag::xart_state(false, None);
                self.xars_attach();
                return Err(e);
            }
        };
        let writable = new.writes_enabled();
        let guard = new.guard_state();
        *store = Some(new);
        drop(store);
        *self.host_store.lock() = Some(host);
        *self.bio_index.lock() = index;
        diag::xart_state(writable, guard);
        self.xars_attach();
        self.keystore_only.store(false, Relaxed);
        *cached = None;
        drop(cached);

        // The default path's ordering stays in run_bringup. SKS has already
        // been initialised, so completion resumes immediately after that step.
        self.finish_keystore_bringup();
        diag::bringup_ended();
        Ok(())
    }

    /// Non-blocking readiness check for trusted-key callbacks (`tk_get_random`,
    /// `tk_seal`, `tk_unseal`). Those run under the keyring core's global
    /// `key_construction_mutex`, so they must fail fast with `EAGAIN` while
    /// bring-up is still running (or the enclave is transiently gated for
    /// sleep) instead of stalling every other key instantiation on the machine.
    pub(crate) fn check_trusted_ready(&self) -> Result<()> {
        let guard = self.endpoints.lock();
        trusted::ready_state(
            self.shutting_down.load(Relaxed),
            self.phase.load(Acquire),
            guard.eps.iter().any(|e| e.id == proto::EP_SKS),
            self.sks_initialized.load(Acquire),
            self.sleep_gate(),
        )
    }

    /// Waits for endpoint discovery and key-store initialisation to finish.
    /// Only for callers outside `key_construction_mutex` (sysfs
    /// `complete_attach` and `/dev/sep-key` ioctls); trusted-key callbacks
    /// must use [`Self::check_trusted_ready`].
    pub(crate) fn wait_for_trusted_ready(&self) -> Result<()> {
        let mut remaining = time::msecs_to_jiffies(EXCHANGE_TIMEOUT_MS);
        let mut guard = self.endpoints.lock();
        loop {
            if self.shutting_down.load(Relaxed) {
                return Err(ENODEV);
            }
            if self.phase.load(Acquire) == PHASE_READY {
                // A completed but failed attach must not look ready.
                if !guard.eps.iter().any(|e| e.id == proto::EP_SKS) {
                    return Err(ENODEV);
                }
                if !self.sks_initialized.load(Acquire) {
                    return Err(EIO);
                }
                return Ok(());
            }
            if remaining == 0 {
                dev_err_ratelimited!(self.dev, "trusted-keys: key-store bringup timed out\n");
                return Err(ETIMEDOUT);
            }
            match self
                .trusted_ready
                .wait_interruptible_timeout(&mut guard, remaining)
            {
                CondVarTimeoutResult::Woken { jiffies } => remaining = jiffies,
                CondVarTimeoutResult::Signal { .. } => return Err(ERESTARTSYS),
                CondVarTimeoutResult::Timeout => remaining = 0,
            }
        }
    }
}

impl ready::Bringup for SepData {
    fn attach_idle_endpoints(&self) {
        self.hdcp_attach();
        self.sse_attach();
        self.hibe_attach();
        self.skdl_attach();
        self.srep_attach();
    }

    // Publish completion under the same lock that trusted consumers inspect.
    // PHASE_READY ends discovery/initialisation; it is not proof of success.
    // Store PHASE_READY before diag/keystore leaves "unknown" (and wakes
    // poll() waiters) and before waking wait_for_trusted_ready() callers so
    // userspace that waits on diag/keystore immediately sees the finished
    // bring-up instead of racing into -EAGAIN.
    fn finish_bringup(&self, keystore_open: bool, keystore_only: bool) {
        let _guard = self.endpoints.lock();
        self.phase.store(PHASE_READY, Release);
        if keystore_open {
            diag::keystore_open();
        }
        if keystore_only {
            diag::keystore_ended();
        } else {
            diag::bringup_ended();
        }
        self.trusted_ready.notify_all();
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_bringup)]
mod tests {
    use super::*;

    #[test]
    fn settle_attach_schedules_only_remaining_quiet_time() {
        const MS: u64 = 1_000_000;
        let start = 1_000 * MS;

        // No endpoints yet at +200 ms: keep waiting up to FIRST_RESPONSE_MS.
        assert_eq!(
            attach_settle_action(start, 0, start + 200 * MS, false, 200, 3000),
            SettleAction::Wait(200)
        );

        // Discovery burst ended at +20 ms; at +200 ms only 20 ms of quiet remain.
        assert_eq!(
            attach_settle_action(start, start + 20 * MS, start + 200 * MS, true, 200, 3000),
            SettleAction::Wait(20)
        );

        // At +220 ms the full 200 ms quiet window has elapsed: advance immediately.
        assert_eq!(
            attach_settle_action(start, start + 20 * MS, start + 220 * MS, true, 200, 3000),
            SettleAction::Advance
        );

        // First-response timeout with no endpoints advances once quiet.
        assert_eq!(
            attach_settle_action(start, 0, start + 3000 * MS, false, 200, 3000),
            SettleAction::Advance
        );
    }

    #[test]
    fn settle_exchange_waits_for_quiet_and_sks() {
        const MS: u64 = 1_000_000;
        let start = 5_000 * MS;

        // Earlier RX from PHASE_ATTACH must not shorten PHASE_EXCHANGE's quiet window.
        assert_eq!(
            exchange_settle_action(start, start - 500 * MS, start + 100 * MS, true, 200, 15000),
            SettleAction::Wait(100)
        );

        // Exchange burst ended at +10 ms; at +200 ms only 10 ms remain.
        assert_eq!(
            exchange_settle_action(start, start + 10 * MS, start + 200 * MS, true, 200, 15000),
            SettleAction::Wait(10)
        );

        // At +210 ms with EP_SKS present, advance immediately.
        assert_eq!(
            exchange_settle_action(start, start + 10 * MS, start + 210 * MS, true, 200, 15000),
            SettleAction::Advance
        );

        // Without EP_SKS, keep waiting until EXCHANGE_TIMEOUT_MS of quiet time.
        assert_eq!(
            exchange_settle_action(start, start + 10 * MS, start + 210 * MS, false, 200, 15000),
            SettleAction::Wait(200)
        );
        assert_eq!(
            exchange_settle_action(start, start + 10 * MS, start + 15_010 * MS, false, 200, 15000),
            SettleAction::Advance
        );
    }

    #[test]
    fn exchange_completes_stac_and_pnon_before_publishing_ready() {
        let order = [
            core::cell::Cell::new(0u8),
            core::cell::Cell::new(0u8),
            core::cell::Cell::new(0u8),
            core::cell::Cell::new(0u8),
            core::cell::Cell::new(0u8),
        ];
        let n = core::cell::Cell::new(0usize);
        let record = |step: u8| {
            let idx = n.get();
            order[idx].set(step);
            n.set(idx + 1);
        };
        finish_exchange_with(
            || record(1),
            || record(2),
            || record(3),
            || record(4),
            || record(5),
        );
        assert_eq!(n.get(), 5);
        assert_eq!(order.map(core::cell::Cell::into_inner), [1, 2, 3, 4, 5]);
    }
}
