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
    bio, diag, module_parameters, pnon, proto, ready, ready::Bringup as _, stac, store, trusted,
    xart_guard, xart_store, SepData, PHASE_ATTACH, PHASE_EXCHANGE, PHASE_READY, SETTLE_WORK_ID,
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

impl SepData {
    pub(crate) fn arm_settle(this: &Arc<SepData>) {
        if this.shutting_down.load(Relaxed) {
            return;
        }
        let delay = time::msecs_to_jiffies(SETTLE_MS);
        let _ = workqueue::system_dfl()
            .enqueue_delayed::<Arc<SepData>, SETTLE_WORK_ID>(this.clone(), delay);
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
        let now = this.rx_count.load(Relaxed);

        // HW: the SEP takes ~265 ms to answer a warm registration, and on the
        // cold-boot path J316s starts discovery ~370 ms after the IMG4 ack.
        // The boot acks count as traffic, so wait for the first endpoint, not
        // the first message, or a quiet gap after IMG4 ends the attach early.
        if this.endpoint_count() == 0 {
            let ticks = this.settle_idle_ticks.load(Relaxed).wrapping_add(1);
            this.settle_idle_ticks.store(ticks, Relaxed);
            if ticks.saturating_mul(u64::from(SETTLE_MS)) < u64::from(FIRST_RESPONSE_MS) {
                Self::arm_settle(this);
                return;
            }
        }

        if now != this.settle_mark.load(Relaxed) {
            this.settle_mark.store(now, Relaxed);
            Self::arm_settle(this);
            return;
        }

        if this.endpoint_count() == 0 {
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

        this.phase.store(PHASE_EXCHANGE, Relaxed);
        this.settle_mark.store(this.rx_count.load(Relaxed), Relaxed);
        this.settle_idle_ticks.store(0, Relaxed);
        this.release_deferred_query();
        Self::arm_settle(this);
    }

    fn tick_exchange(this: &Arc<SepData>) {
        let now = this.rx_count.load(Relaxed);

        if now != this.settle_mark.load(Relaxed) {
            this.settle_mark.store(now, Relaxed);
            this.settle_idle_ticks.store(0, Relaxed);
            Self::arm_settle(this);
            return;
        }

        // The endpoint ladder climbs 7 -> 11 (sbio, scrd) -> 12 (the key
        // store, EP 0x12). The SEP can advertise the key store a beat after it
        // falls briefly quiet following scrd, so treating any count past the
        // pre-exchange baseline as "done" races that last step and strands the
        // boot at 11 endpoints with no key store. Wait through quiescence until
        // the key store itself is advertised, bounded by the same
        // EXCHANGE_TIMEOUT_MS. A boot that already has it exits immediately, so
        // healthy boots are unaffected; this also drops the hardcoded endpoint
        // count, which is not portable across SoCs.
        if !this.endpoint_present(proto::EP_SKS) {
            let ticks = this.settle_idle_ticks.load(Relaxed).wrapping_add(1);
            this.settle_idle_ticks.store(ticks, Relaxed);
            if ticks.saturating_mul(u64::from(SETTLE_MS)) < u64::from(EXCHANGE_TIMEOUT_MS) {
                Self::arm_settle(this);
                return;
            }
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
        // `PHASE_READY` store, see `ready`. The summary reads the key-store
        // state `finish_bringup()` sets, so it follows the store.
        ready::publish(&**this, keystore_open, keystore_only, || {});
        diag::log_summary(&this.dev);
        // As macOS does once the enclave is up. The boot-policy digest read
        // follows when it is done, see the work item.
        Self::queue_stac_online(this.clone());
        // Record xars availability; OOL is registered lazily at shutdown.
        this.xars_attach();
        Self::arm_settle(this);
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
