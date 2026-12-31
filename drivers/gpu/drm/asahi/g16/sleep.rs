// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! System sleep: the firmware goes idle, its domain goes off, and it restarts warm.
//!
//! The firmware isn't initialized again. It keeps its rings and state in DRAM, so a restart is
//! the RTKit handshake. That only works after a real wake: iBoot's last wake program reprograms
//! the GPU's tables with the domain on and leaves it off, and after a stop with no sleep the
//! firmware doesn't answer the handshake.
//!
//! So `.prepare` only drains and closes publication, and the stop is left to the sleep's commit,
//! which runs it with interrupts off and every refusal behind it. A sleep refused before then
//! finds the firmware never stopped. The order is G17's, which macOS's power words on T8132
//! agree with. The configured stop determines when the PMP vote is withdrawn.
//!
//! Only a real wake restarts the firmware. A sleep refused after a stop leaves it stopped and
//! publication closed until the next real sleep, with the domain on.
//!
//! G15C saves SRAM and withdraws its PMP request in `.prepare` while the provider can
//! acknowledge. Cancellation discards the snapshot and reasserts the request. A real wake
//! restores SRAM before RUN. G15S still stops in `.prepare`.

use core::sync::atomic::Ordering;

use kernel::{
    bindings,
    prelude::*,
    sync::Arc,
    time::{delay::fsleep, Delta},
    workqueue::{DelayedWork, Work},
};

use super::hw::{SleepSram, SleepStop};
use super::job::{self, Completions};
use super::recovery::now_ns;
use super::regs::{self, ASC_RUN};
use super::{Firmware, Gpu, Shared};
use crate::driver::{AsahiPlatformDriverData, SleepOps};
use crate::gpu::HibRestoreContain;

/// Time work in flight gets to finish before the sleep is refused.
const DRAIN_NS: u64 = 3_000_000_000;
const DRAIN_TICK_MS: i64 = 2;
/// Jobs that can wait for the firmware's start after a hibernation without an allocation.
const HIB_JOBS: usize = 128;

extern "C" {
    fn asahi_g16_tvm_enable(dev: *mut core::ffi::c_void) -> core::ffi::c_int;
    fn asahi_g16_commit_prepare_ex(
        dev: *mut core::ffi::c_void,
        rtk: *mut bindings::apple_rtkit,
        quiet: bool,
        sram_offset: u64,
        save_len: usize,
        restore_len: usize,
    ) -> *mut core::ffi::c_void;
    fn asahi_g16_stop_now(
        dev: *mut core::ffi::c_void,
        rtk: *mut bindings::apple_rtkit,
        sram_offset: u64,
        save_len: usize,
        restore_len: usize,
    ) -> *mut core::ffi::c_void;
    fn asahi_g16_sram_restore() -> core::ffi::c_int;
    fn asahi_g17_pmp_request(dev: *mut core::ffi::c_void, enable: bool) -> core::ffi::c_int;
    fn apple_rtkit_resume_rx(rtk: *mut bindings::apple_rtkit);
    fn asahi_g17_commit_finish(commit: *mut core::ffi::c_void, saved: *mut u32) -> bool;
    fn asahi_g17_power_auto_off(dev: *mut core::ffi::c_void, saved: *mut u32) -> core::ffi::c_int;
    fn asahi_g17_power_lower(dev: *mut core::ffi::c_void) -> core::ffi::c_int;
    fn asahi_g17_power_raise(dev: *mut core::ffi::c_void, saved: u32) -> core::ffi::c_int;
    fn asahi_g17_power_auto_on(dev: *mut core::ffi::c_void, saved: u32) -> core::ffi::c_int;
    fn asahi_g16_register_pm_notify(
        dev: *mut core::ffi::c_void,
        post_suspend: unsafe extern "C" fn(*mut bindings::device),
    ) -> core::ffi::c_int;
    fn asahi_sleep_pd_suspend_noirq_hold(
        dev: *mut core::ffi::c_void,
        hold_firmware: bool,
    ) -> core::ffi::c_int;
}

impl Firmware {
    /// Nothing published, nothing waiting and no recovery under way.
    fn sleep_quiet(&mut self) -> Result<bool> {
        self.drain_rings()?;
        Ok(self.engine.flights.is_empty()
            && self.engine.pending.is_empty()
            && !self.engine.frozen
            && !self.slots.scrubbing_active()
            && self.recovery_idle()?)
    }

    /// The run bit and the RTKit handshake, with the firmware's state as it was left. `held`:
    /// the stop masked the mailbox's receive interrupt, which comes back with the receive path.
    fn sleep_restart(&mut self, held: bool) -> Result {
        // Start the next render on each pass slot fresh after the firmware restarts, and the
        // next compute of every UMA manager left bound from a reloaded record.
        self.pools.invalidate();
        self.slots.restart_compute_uma();
        self.session.rtkit.warm_restart()?;
        if held {
            // SAFETY: The RTKit handle lasts until reboot; the stop masked the interrupt once.
            unsafe { apple_rtkit_resume_rx(self.session.rtkit.as_raw()) };
        }
        let control = self.session.regs.asc_control()?;
        if held {
            dev_info!(
                self.session.dev.as_ref(),
                "GPU firmware restart: ASC control {:#x} with GFX back on\n",
                control
            );
        }
        self.session.regs.set_asc_control(control | ASC_RUN)?;
        regs::mb();
        self.session.rtkit.boot()?;
        if self.session.idle_power_off() {
            match super::channel::devctl_submit(
                &mut self.session,
                &mut self.channels,
                &mut self.events,
                &self.init,
                &super::fw::channels::DevCtl::idle_power_off(true),
                true,
            ) {
                Ok(()) | Err(EAGAIN) => {}
                Err(error) => {
                    dev_warn!(
                        self.session.dev.as_ref(),
                        "G16: post-sleep idle_power_off re-arm failed: {:?}\n",
                        error
                    );
                }
            }
        }
        Ok(())
    }
}

impl Shared {
    /// The PMP's request for the GPU, where the device tree names one. The PMP may use a device
    /// whose request is set, so it's only ever set with the domain on.
    pub(crate) fn pmp_request(&self, enable: bool) {
        let _ = self.set_pmp_request(enable);
    }

    fn set_pmp_request(&self, enable: bool) -> Result {
        // SAFETY: `dev` is the live GPU device.
        let ret = unsafe { asahi_g17_pmp_request(self.dev.as_raw().cast(), enable) };
        if ret != 0 {
            dev_warn!(
                self.dev.as_ref(),
                "PMP request for the GPU, {}: {}\n",
                if enable { "on" } else { "off" },
                ret
            );
        }
        kernel::error::to_result(ret)
    }

    fn lower_domain(&self) {
        // Before the domain goes: the PMP reads the GPU's counters while its request is set.
        self.pmp_request(false);
        let mut saved = 0;
        // SAFETY: `dev` is the live GPU device and `saved` is writable.
        let ret = unsafe { asahi_g17_power_auto_off(self.dev.as_raw().cast(), &mut saved) };
        if ret != 0 {
            dev_warn!(self.dev.as_ref(), "GPU domain, automatic off: {}\n", ret);
        }
        self.sleep_ps.store(saved, Ordering::Relaxed);
        // SAFETY: `dev` is the live GPU device.
        let ret = unsafe { asahi_g17_power_lower(self.dev.as_raw().cast()) };
        if ret != 0 {
            dev_warn!(self.dev.as_ref(), "GPU domain slow to go off: {}\n", ret);
        }
    }

    fn raise_domain(&self) -> Result {
        let saved = self.sleep_ps.load(Ordering::Relaxed);
        // SAFETY: `dev` is the live GPU device.
        kernel::error::to_result(unsafe { asahi_g16_tvm_enable(self.dev.as_raw().cast()) })?;
        // SAFETY: `dev` is the live GPU device.
        kernel::error::to_result(unsafe {
            asahi_g17_power_raise(self.dev.as_raw().cast(), saved)
        })?;
        // SAFETY: `dev` is the live GPU device.
        kernel::error::to_result(unsafe {
            asahi_g17_power_auto_on(self.dev.as_raw().cast(), saved)
        })
    }

    /// With the sleeping flag set, joins whatever may be reading the firmware's registers.
    fn join_workers(self: &Arc<Self>) {
        // Dropping the handle cancels an expiry that's still pending.
        self.cancel_resnap();
        // SAFETY: An initialized, pinned delayed work of this Shared. A pending callback owned
        // one Arc that it can no longer reclaim. Later enqueues run into the sleeping check.
        let cancelled = unsafe {
            let work = Work::raw_get(DelayedWork::raw_as_work(&self.poll));
            let delayed = kernel::container_of!(work, bindings::delayed_work, work);
            bindings::cancel_delayed_work_sync(delayed)
        };
        if cancelled {
            // SAFETY: See above.
            drop(unsafe { Arc::from_raw(Arc::as_ptr(self)) });
        }
        // SAFETY: Same contract for the idle UMA shrink delayed work of this Shared.
        let shrink_cancelled = unsafe {
            let work = Work::raw_get(DelayedWork::raw_as_work(&self.uma_shrink));
            let delayed = kernel::container_of!(work, bindings::delayed_work, work);
            bindings::cancel_delayed_work_sync(delayed)
        };
        if shrink_cancelled {
            // SAFETY: See above.
            drop(unsafe { Arc::from_raw(Arc::as_ptr(self)) });
        }
        self.events.drain();
        self.events_unbound.drain();
        // `sleeping` is already set, so draining queued scrubs under `scrub_queue`
        // guarantees no concurrent `enqueue_scrubs()` can still queue onto `scrub_wq`
        // while `scrub_wq.drain()` runs. Drop each drained item outside the spinlock.
        loop {
            let item = self.scrub_queue.lock().pop();
            let Some(item) = item else {
                break;
            };
            drop(item);
        }
        self.scrub_wq.drain();
        self.grow_wq.drain();
        self.feed.pause();
        self.feed_wq.drain();
        self.feed.release_floor();
    }

    /// Waits for what's been published to retire. The poll work keeps running meanwhile.
    fn wait_quiet(self: &Arc<Self>, deadline: u64) -> Result {
        loop {
            self.check()?;
            let now = now_ns();
            {
                let mut state = self.state.lock();
                let firmware = state.as_deref_mut().ok_or(ENODEV)?;
                if firmware.sleep_quiet()? {
                    return Ok(());
                }
            }
            if now >= deadline {
                return Err(EBUSY);
            }
            self.poll_now();
            fsleep(Delta::from_millis(DRAIN_TICK_MS));
        }
    }

    /// Leaves the stop to the sleep's commit, or with [`SleepStop::Prepare`] stops the firmware
    /// now. False, with the reason logged, if neither can be.
    fn leave_for_commit(
        &self,
        firmware: &mut Firmware,
        stop: SleepStop,
        quiet: bool,
        sram: Option<SleepSram>,
    ) -> bool {
        let dev = self.dev.as_raw().cast();
        let rtk = firmware.session.rtkit.as_raw();
        let (start, save, restore) =
            sram.map_or((0, 0, 0), |r| (r.start as u64, r.save, r.restore));
        // SAFETY: `dev` and RTKit stay live, and `.complete` releases the registration.
        let commit = unsafe {
            match stop {
                SleepStop::Commit => {
                    asahi_g16_commit_prepare_ex(dev, rtk, quiet, start, save, restore)
                }
                SleepStop::Prepare => asahi_g16_stop_now(dev, rtk, start, save, restore),
            }
        };
        match kernel::error::from_err_ptr(commit) {
            Ok(commit) => {
                self.sleep_commit.store(commit, Ordering::Release);
                true
            }
            Err(error) => {
                dev_warn!(
                    self.dev.as_ref(),
                    "no GPU stop for the sleep ({:?}): refusing the sleep\n",
                    error
                );
                false
            }
        }
    }

    /// Whether the commit stopped the firmware, if the stop was left to it.
    fn sleep_commit_finish(&self) -> Option<bool> {
        let commit = self.sleep_commit.swap(core::ptr::null_mut(), Ordering::AcqRel);
        if commit.is_null() {
            return None;
        }
        let mut saved = self.sleep_ps.load(Ordering::Relaxed);
        // SAFETY: `commit` came from prepare or stop_now and is finished only once.
        let stopped = unsafe { asahi_g17_commit_finish(commit, &mut saved) };
        self.sleep_ps.store(saved, Ordering::Relaxed);
        Some(stopped)
    }

    /// Waits for quiet, closes publication and leaves the stop to the commit. Refuses if the
    /// commit can't take it: a stop here loses the GPU after a refused sleep. A refusal
    /// changes nothing.
    fn sleep_down(
        self: &Arc<Self>,
        stop: SleepStop,
        quiet: bool,
        sram: Option<SleepSram>,
    ) -> Result {
        // A prepare-time stop withdraws the request itself after clearing RUN. For a
        // deferred SRAM stop, withdraw it while the PMP can still acknowledge.
        let early = stop == SleepStop::Commit && (quiet || sram.is_some());
        if self.sleep_dark_held.load(Ordering::Acquire) {
            // Still parked from a dark wake: firmware is stopped, SRAM is saved and
            // `sleep_ps` holds the awake word. Keep GFX off without overwriting it.
            // SAFETY: `dev` is the live GPU device.
            let ret = unsafe { asahi_g17_power_lower(self.dev.as_raw().cast()) };
            if ret != 0 {
                dev_warn!(self.dev.as_ref(), "GPU domain slow to go off: {}\n", ret);
            }
            return Ok(());
        }
        if self.sleeping.load(Ordering::Acquire) {
            // After a sleep refused past the stop, or on a GPU that a hibernation lost, only the
            // domain is left to lower.
            self.lower_domain();
            if self.hib_closed.load(Ordering::Acquire) {
                self.hib_lowered.store(true, Ordering::Release);
            }
            return Ok(());
        }
        if self.crashed.load(Ordering::Acquire) {
            // Nothing to save: the domain only has to be off for the sleep.
            self.sleeping.store(true, Ordering::Release);
            self.join_workers();
            self.lower_domain();
            return Ok(());
        }
        self.wait_quiet(now_ns().saturating_add(DRAIN_NS))?;
        self.sleeping.store(true, Ordering::Release);
        self.join_workers();
        let left = {
            let mut state = self.state.lock();
            match state.as_deref_mut() {
                Some(firmware) => firmware
                    .sleep_quiet()
                    .and_then(|quiet| if quiet { Ok(()) } else { Err(EBUSY) })
                    .and_then(|_| {
                        if self.leave_for_commit(firmware, stop, quiet, sram) {
                            if early {
                                if let Err(error) = self.set_pmp_request(false) {
                                    let _ = self.sleep_commit_finish();
                                    self.pmp_request(true);
                                    return Err(error);
                                }
                            }
                            firmware.power.release_clpc_now();
                            firmware.events.invalidate_statistics();
                            self.active_flights.store(0, Ordering::Release);
                            Ok(())
                        } else {
                            Err(EBUSY)
                        }
                    }),
                None => Err(ENODEV),
            }
        };
        match left {
            Ok(()) => Ok(()),
            Err(error) => {
                self.feed.resume();
                self.sleeping.store(false, Ordering::Release);
                self.poll_now();
                Err(error)
            }
        }
    }

    /// Waits for quiet and closes publication for a hibernation. The firmware keeps running, idle:
    /// after a stop with no real wake it wouldn't start again. A refusal changes nothing.
    fn hib_close(self: &Arc<Self>) -> Result {
        // A sleep refused past the stop already closed publication and left nothing running.
        if self.sleeping.load(Ordering::Acquire) {
            return Ok(());
        }
        let lost = self.crashed.load(Ordering::Acquire);
        if !lost {
            self.wait_quiet(now_ns().saturating_add(DRAIN_NS))?;
        }
        self.sleeping.store(true, Ordering::Release);
        self.join_workers();
        self.hib_closed.store(true, Ordering::Release);
        if lost {
            return Ok(());
        }
        let quiet = match self.state.lock().as_deref_mut() {
            Some(firmware) => firmware.sleep_quiet().inspect(|&quiet| {
                if quiet {
                    // The image must not hold the floors as taken, as for a sleep.
                    firmware.power.release_clpc_now();
                }
            }),
            None => Err(ENODEV),
        };
        match quiet {
            Ok(true) => Ok(()),
            Ok(false) => {
                self.hib_reopen();
                Err(EBUSY)
            }
            Err(error) => {
                self.hib_reopen();
                Err(error)
            }
        }
    }

    /// Reopens publication to the firmware that never stopped.
    fn hib_reopen(self: &Arc<Self>) {
        // A lost GPU stays closed. No poll pass comes to fail what is queued.
        if self.crashed.load(Ordering::Acquire) {
            if self.hib_closed.load(Ordering::Acquire) {
                self.hib_failed(self.check().err().unwrap_or(EIO));
            }
            return;
        }
        if !self.hib_closed.swap(false, Ordering::AcqRel) {
            return;
        }
        self.feed.resume();
        self.sleeping.store(false, Ordering::Release);
        self.poll_now();
    }

    /// Keeps the firmware stopped after a sleep that never reached the hardware. False if
    /// there's no domain to keep it in.
    fn sleep_hold(self: &Arc<Self>) -> bool {
        if self.crashed.load(Ordering::Acquire) || self.raise_domain().is_err() {
            return false;
        }
        dev_warn!(
            self.dev.as_ref(),
            "sleep refused: GPU firmware stays stopped until a real sleep\n"
        );
        true
    }

    /// Raises the domain and restarts the firmware. A failure loses the device. `held`: the
    /// stop was made in `.prepare`, with the mailbox's receive interrupt masked.
    fn sleep_up(self: &Arc<Self>, held: bool, restore_sram: bool) -> Result {
        let started = now_ns();
        let result = {
            let mut state = self.state.lock();
            match state.as_deref_mut() {
                Some(firmware) if !self.crashed.load(Ordering::Acquire) => {
                    self.raise_domain().and_then(|_| {
                        // As macOS: the request once the domain is on, before the firmware's
                        // mailbox and handshake.
                        self.pmp_request(true);
                        if restore_sram {
                            // The SRAM the stop saved, back before the run bit, as macOS does.
                            // SAFETY: Writes back what the stop saved, with GFX on.
                            let ret = unsafe { asahi_g16_sram_restore() };
                            if ret != 0 {
                                dev_warn!(
                                    self.dev.as_ref(),
                                    "GPU SRAM not written back: {}\n", ret
                                );
                            }
                        }
                        firmware.sleep_restart(held).map(|()| {
                            firmware.events.invalidate_statistics();
                        })
                    })
                }
                _ => self.raise_domain(),
            }
        };
        self.sleep_epoch.fetch_add(1, Ordering::AcqRel);
        self.sleeping.store(false, Ordering::Release);
        match result {
            Ok(()) => {
                dev_info!(
                    self.dev.as_ref(),
                    "GPU firmware back in {} us\n",
                    now_ns().saturating_sub(started) / 1000
                );
                self.feed.resume();
                self.poll_now();
                Ok(())
            }
            Err(error) => {
                dev_err!(self.dev.as_ref(), "GPU firmware did not come back: {:?}\n", error);
                self.fail_stop(error);
                Err(error)
            }
        }
    }
}

impl Gpu {
    /// Called before any device suspends. Only a sleep that powers the SoC down gets here.
    fn sleep_prepare(&self) -> Result {
        if !self.cfg.deep_sleep {
            return Err(EBUSY);
        }
        let result = self.shared.sleep_down(
            self.cfg.sleep_stop,
            self.cfg.sleep_quiet_stop,
            self.cfg.sleep_sram,
        );
        if let Err(error) = result {
            dev_warn!(self.shared.dev.as_ref(), "GPU refused sleep: {:?}\n", error);
        }
        result
    }

    /// Called after every device resumed, whether or not the sleep reached the hardware.
    fn sleep_complete(&self) {
        // Closed by a hibernation, not by a sleep. Still so here only after a power-off, with the
        // firmware yet to start (the PM notifier does that) or the device lost. A later sleep
        // lowered the lost one's domain: raise it, as for any other lost GPU.
        if self.shared.hib_closed.load(Ordering::Acquire) {
            if self.shared.hib_lowered.swap(false, Ordering::AcqRel) {
                if let Err(error) = self.shared.raise_domain() {
                    dev_warn!(
                        self.shared.dev.as_ref(),
                        "GPU domain not back after the sleep: {:?}\n",
                        error
                    );
                }
            }
            return;
        }
        if !self.shared.sleeping.load(Ordering::Acquire) {
            return;
        }
        // SAFETY: Reads global flag words.
        let real = unsafe { bindings::pm_resume_via_firmware() };
        // SAFETY: Reads global flag words.
        let dark = unsafe { bindings::pm_dark_wake() };
        let stopped = self.shared.sleep_commit_finish();
        let held = self.cfg.sleep_stop == SleepStop::Prepare;
        let was_dark = self.shared.sleep_dark_held.load(Ordering::Acquire);
        if stopped == Some(false) && !real && !was_dark {
            dev_info!(
                self.shared.dev.as_ref(),
                "sleep refused before the commit: GPU firmware never stopped\n"
            );
            if self.cfg.sleep_quiet_stop || self.cfg.sleep_sram.is_some() {
                self.shared.pmp_request(true);
            }
            self.shared.feed.resume();
            self.shared.sleeping.store(false, Ordering::Release);
            self.shared.poll_now();
            return;
        }
        if dark && (real || was_dark) {
            self.shared.sleep_dark_held.store(true, Ordering::Release);
            dev_info!(
                self.shared.dev.as_ref(),
                "dark wake: GPU firmware stays stopped\n"
            );
            return;
        }
        self.shared.sleep_dark_held.store(false, Ordering::Release);
        let woken = real || was_dark;
        if !woken && self.shared.sleep_hold() {
            return;
        }
        let restore_sram = woken
            && (was_dark || stopped == Some(true) || (stopped.is_none() && held))
            && self.cfg.sleep_sram.is_some();
        let _ = self.shared.sleep_up(held, restore_sram);
    }

    /// Runs at `PM_POST_SUSPEND` if a dark-wake re-entry failed before `.prepare` reached us.
    fn sleep_dark_finish(&self) {
        // SAFETY: Reads a global flag word.
        if !self.shared.sleep_dark_held.load(Ordering::Acquire)
            || unsafe { bindings::pm_dark_wake() }
        {
            return;
        }
        self.shared.sleep_dark_held.store(false, Ordering::Release);
        let held = self.cfg.sleep_stop == SleepStop::Prepare;
        let restore_sram = self.cfg.sleep_sram.is_some();
        dev_info!(
            self.shared.dev.as_ref(),
            "dark wake over without a resume: restarting GPU firmware\n"
        );
        let _ = self.shared.sleep_up(held, restore_sram);
    }
}

impl Firmware {
    /// Whether the memory that a firmware reads may be written: nothing is published, and no
    /// firmware runs. Needs the GPU's domain on.
    fn hib_check_idle(&self) -> Result {
        if !self.engine.flights.is_empty() || self.recovery.failed().is_some() {
            return Err(EBUSY);
        }
        super::boot::hib_check_stopped(&self.session)
    }

    /// Everything a new firmware needs in memory, as at the first start, with the live VMs' roots
    /// and none of the old firmware's state. After [`Self::hib_check_idle`].
    fn hib_prepare(&mut self, cold: KVec<u64>) -> Result {
        self.init.hib_rewrite()?;
        self.channels.hib_reset()?;
        self.graph.hib_clear()?;
        self.engine.hib_reset();
        self.power.hib_reset();
        self.pools.invalidate();
        self.slots.restart_compute_uma();
        self.slots.invalidate_scrub();
        regs::mb();
        let uat = self.session.uat();
        {
            let mut window = self.objects.window.lock();
            window.hib_reset(cold);
            window.bootstrap(self.session.dev.as_ref(), &uat)?;
        }
        let bound = uat.hib_restore_bindings()?;
        super::uat::tlbi_all();
        uat.check_adopted_bindings()?;
        dev_info!(
            self.session.dev,
            "GPU restart: tables and objects ready, {} address spaces kept\n",
            bound
        );
        Ok(())
    }

    fn hib_start(&mut self, loader: Option<&super::regs::Mapping>) -> Result {
        super::boot::hib_start(
            &mut self.session,
            &mut self.events,
            &self.init,
            &mut self.channels,
            &self.objects.window,
            self.cfg,
            loader,
        )?;
        self.init_graphs()
    }
}

impl Shared {
    /// After a power-off, before anything is thawed: programs may change their address spaces
    /// from then on, which needs the tables in place.
    fn hib_cold_prepare(&self) -> Result {
        // Before anything is changed: whether the firmware can be started later at all.
        if !self.pm_notified.load(Ordering::Acquire) {
            return Err(ENODEV);
        }
        let start = match self.state.lock().as_deref() {
            Some(firmware) => firmware.session.adt.layout.start,
            None => return Err(ENODEV),
        };
        if start != super::hw::Start::Wake25G83 {
            return Err(ENOTSUPP);
        }
        // Not under the locks below, which are also taken where fences are signalled.
        let mut events = super::event::Events::new();
        events.reserve()?;
        let recovery = super::recovery::Recovery::new()?;
        let cold = super::uat::Window::cold_buffer()?;
        let mut saved = 0;
        // SAFETY: `dev` is the live GPU device and `saved` is writable.
        kernel::error::to_result(unsafe {
            asahi_g17_power_auto_off(self.dev.as_raw().cast(), &mut saved)
        })?;
        self.sleep_ps.store(saved, Ordering::Relaxed);
        self.hib_cold_tables(saved, events, recovery, cold)
            .inspect_err(|_| self.hib_auto_on())
    }

    /// Gives the GPU's domain the automatic power management back that the preparation switched
    /// off, or it would stay off until a reboot.
    fn hib_auto_on(&self) {
        let saved = self.sleep_ps.load(Ordering::Relaxed);
        // SAFETY: `dev` is the live GPU device.
        let ret = unsafe { asahi_g17_power_auto_on(self.dev.as_raw().cast(), saved) };
        if ret != 0 {
            dev_warn!(self.dev.as_ref(), "GPU domain, automatic on: {}\n", ret);
        }
    }

    /// The part of the preparation that needs the GPU's domain on.
    fn hib_cold_tables(
        &self,
        saved: u32,
        mut events: super::event::Events,
        recovery: super::recovery::Recovery,
        cold: KVec<u64>,
    ) -> Result {
        // SAFETY: `dev` is the live GPU device.
        let enabled =
            kernel::error::to_result(unsafe { asahi_g16_tvm_enable(self.dev.as_raw().cast()) });
        // Also after a failure, as its automatic power management is off since above.
        // SAFETY: `dev` is the live GPU device.
        let raised = kernel::error::to_result(unsafe {
            asahi_g17_power_raise(self.dev.as_raw().cast(), saved)
        });
        enabled?;
        raised?;
        // Before the first write. Nothing publishes in between: publication is closed.
        let generation = match self.state.lock().as_deref_mut() {
            Some(firmware) => {
                firmware.hib_check_idle()?;
                firmware.pools.hib_advance()
            }
            None => return Err(ENODEV),
        };
        self.vms.hib_reseed(generation)?;
        let mut state = self.state.lock();
        let firmware = state.as_deref_mut().ok_or(ENODEV)?;
        events.configure_telemetry(
            firmware.cfg.telemetry_protocol,
            firmware.power.top,
            super::stats::MAX_AGE_NS,
        );
        firmware.hib_prepare(cold)?;
        firmware.events = events;
        firmware.recovery = recovery;
        Ok(())
    }

    /// The GPU does not come back: fails what programs had queued, as no poll pass comes to do it.
    fn hib_failed(&self, error: Error) {
        let mut done = Completions::new();
        if let Some(firmware) = self.state.lock().as_deref_mut() {
            firmware.fail_stop(error, &mut done);
        }
        self.fail_stop(error);
        job::complete_all(done);
        self.notify_wedged();
    }

    /// Starts the firmware without the device lock, which is also taken where fences are
    /// signalled: the start waits for the PMP and for RTKit, whose worker allocates. Nothing else
    /// finds the firmware meanwhile, and new jobs wait in `hib_jobs`. Also returns whether the
    /// start switched the domain's automatic power management on.
    fn hib_start(
        self: &Arc<Self>,
        loader: Option<&super::regs::Mapping>,
    ) -> (Result, bool) {
        // Before the locks: under them the list can only grow without reclaim, and a failure costs
        // a program its queue. If this allocation fails, the list grows as it is filled.
        let jobs = KVec::with_capacity(HIB_JOBS, GFP_KERNEL).unwrap_or_default();
        let mut firmware = {
            let mut state = self.state.lock();
            let Some(firmware) = state.take() else {
                return (Err(ENODEV), false);
            };
            *self.hib_jobs.lock() = Some(jobs);
            firmware
        };
        let result = firmware.hib_start(loader);
        let automatic = firmware.session.auto_pm_enabled();
        let mut done = Completions::new();
        let jobs = {
            let mut state = self.state.lock();
            let mut jobs = self.hib_jobs.lock().take().unwrap_or_default();
            // Publication is still closed: these only join the engine's queue, in order.
            for (job, accepted) in jobs.iter_mut() {
                *accepted = self.submit_locked(&mut firmware, job.clone(), &mut done);
            }
            *state = Some(firmware);
            jobs
        };
        job::complete_all(done);
        for (job, accepted) in jobs {
            if let Err(error) = accepted {
                job.refused(error);
            }
        }
        (result, automatic)
    }

    /// After the PMP's own restore: starts the firmware and reopens publication.
    fn hib_cold_start(self: &Arc<Self>) {
        if !self.hib_cold.swap(false, Ordering::AcqRel) {
            return;
        }
        let started = now_ns();
        // Mapped here, as in the preparation: not under the lock.
        let table = match self.state.lock().as_deref() {
            Some(firmware) => super::boot::loader_table(&firmware.session, &firmware.init),
            None => None,
        };
        let loader = table
            .map(|(phys, size)| super::regs::Mapping::write_combined(phys, size))
            .transpose();
        let (result, automatic) = match &loader {
            Ok(loader) => self.hib_start(loader.as_ref()),
            Err(error) => (Err(*error), false),
        };
        // Also after a failure. As after a sleep, before the PMP's request is set.
        if !automatic {
            self.hib_auto_on();
        }
        self.sleep_epoch.fetch_add(1, Ordering::AcqRel);
        match result {
            Ok(()) => {
                self.pmp_request(true);
                dev_info!(
                    self.dev.as_ref(),
                    "GPU firmware started again after the power-off, in {} us\n",
                    now_ns().saturating_sub(started) / 1000
                );
                self.hib_reopen();
            }
            Err(error) => {
                dev_err!(
                    self.dev.as_ref(),
                    "GPU firmware did not start after the power-off: {:?}\n",
                    error
                );
                self.hib_failed(error);
            }
        }
    }
}

/// Whether the machine was powered off between the image and this restore.
fn hib_cold() -> bool {
    // SAFETY: Reads a global hibernation state flag.
    crate::gpu::hib_restore_is_cold(unsafe { bindings::pm_hibernate_restored_cold() })
}

/// After a power-off the firmware starts from zero, as at a boot: its data and the page tables it
/// shares with the driver are in reserved memory, which the image doesn't hold. The programs'
/// queues are the driver's alone, and they and their address spaces stay. If it doesn't start, the
/// device is lost until a reboot, and the system stays up.
impl HibRestoreContain for Gpu {
    fn hib_restore_contain(&self) {
        if hib_cold() {
            // Publication stays closed, so that no worker reads a register of the dead firmware.
            self.shared.sleeping.store(true, Ordering::Release);
            self.shared.hib_closed.store(true, Ordering::Release);
            // The image may be from a dark wake. The firmware that was kept stopped for the
            // resume is gone: the PM notifier must not restart it.
            self.shared.sleep_dark_held.store(false, Ordering::Release);
            if !self.shared.crashed.load(Ordering::Acquire) {
                self.shared.hib_cold.store(true, Ordering::Release);
            }
        }
    }

    fn hib_freeze(&self) -> Result {
        self.shared.hib_close().inspect_err(|error| {
            dev_warn!(
                self.shared.dev.as_ref(),
                "GPU refused hibernation: {:?}\n",
                error
            );
        })
    }

    fn hib_thaw(&self) {
        self.shared.hib_reopen();
    }

    fn holds_pd_across_freeze(&self) -> bool {
        true
    }

    fn hib_poweroff(&self) -> Result {
        self.hib_freeze()
    }

    fn hib_restore(&self, _start_cpu: &dyn Fn(), _stop_cpu: &dyn Fn()) {
        // Also the end of a hibernation that failed to power off.
        if !hib_cold() {
            self.shared.hib_reopen();
            return;
        }
        if !self.shared.hib_cold.load(Ordering::Acquire) {
            // Lost before the image: the same.
            self.shared
                .hib_failed(self.shared.check().err().unwrap_or(EIO));
            return;
        }
        if let Err(error) = self.shared.hib_cold_prepare() {
            self.shared.hib_cold.store(false, Ordering::Release);
            dev_err!(
                self.shared.dev.as_ref(),
                "GPU not ready for a start after the power-off: {:?}\n",
                error
            );
            self.shared.hib_failed(error);
        }
    }
}

/// # Safety
///
/// `dev` must be a device this driver is bound to, as for a PM core callback.
unsafe fn sleep_gpu<'a>(dev: *mut bindings::device) -> Option<&'a Arc<Gpu>> {
    // SAFETY: Probe stored a `Pin<KBox<Option<AsahiPlatformDriverData>>>` here, and the PM core
    // keeps the device bound for the duration of a callback.
    let data = unsafe {
        &*bindings::dev_get_drvdata(dev).cast::<Option<AsahiPlatformDriverData<'a>>>()
    };
    data.as_ref()?.g16.as_ref()
}

/// Runs before any device suspends, so the GPU goes first and work still in flight can finish.
unsafe extern "C" fn sleep_prepare(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Reads a global flag word.
    if !unsafe { bindings::pm_suspend_via_firmware() } {
        return 0;
    }
    // SAFETY: Called by the PM core.
    match unsafe { sleep_gpu(dev) } {
        Some(gpu) => kernel::error::from_result(|| gpu.sleep_prepare().map(|_| 0)),
        None => EBUSY.to_errno(),
    }
}

/// Runs after every device resumed. Does nothing unless [`sleep_prepare`] closed publication.
unsafe extern "C" fn sleep_complete(dev: *mut bindings::device) {
    // SAFETY: Called by the PM core.
    if let Some(gpu) = unsafe { sleep_gpu(dev) } {
        gpu.sleep_complete();
    }
}

/// Holds the GPU's attached power domain across `suspend_noirq` whenever firmware stays live
/// past `suspend_noirq` (always in s2idle, and in firmware-driven sleep while a commit-time stop
/// is armed).
unsafe extern "C" fn sleep_suspend_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    let hold_firmware = unsafe { sleep_gpu(dev) }.is_some_and(|gpu| {
        gpu.cfg.sleep_stop == SleepStop::Commit
            && !gpu.shared.sleep_commit.load(Ordering::Acquire).is_null()
    });
    // SAFETY: `dev` is a bound GPU device with sleep_pd initialized at probe.
    unsafe { asahi_sleep_pd_suspend_noirq_hold(dev.cast(), hold_firmware) }
}

/// Before the image is taken.
unsafe extern "C" fn sleep_freeze(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    match unsafe { sleep_gpu(dev) } {
        Some(gpu) => kernel::error::from_result(|| gpu.hib_freeze().map(|_| 0)),
        None => 0,
    }
}

/// The firmware runs on while the image is taken: its domain stays on. The same for `poweroff`,
/// which only a hibernation through a platform driver has. That can still fail, and
/// `restore_noirq` ends the hold then as well.
unsafe extern "C" fn sleep_freeze_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    let hold = unsafe { sleep_gpu(dev) }.is_some_and(|gpu| gpu.holds_pd_across_freeze());
    // SAFETY: `dev` is a bound GPU device with sleep_pd initialized at probe.
    unsafe { asahi_sleep_pd_suspend_noirq_hold(dev.cast(), hold) }
}

/// The image is taken, or the hibernation failed.
unsafe extern "C" fn sleep_thaw(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    if let Some(gpu) = unsafe { sleep_gpu(dev) } {
        gpu.hib_thaw();
    }
    0
}

/// Before the power-off, with the image written.
unsafe extern "C" fn sleep_poweroff(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    match unsafe { sleep_gpu(dev) } {
        Some(gpu) => kernel::error::from_result(|| gpu.hib_poweroff().map(|_| 0)),
        None => 0,
    }
}

/// On the restored kernel, before any worker runs: the hold the image was taken with goes, and
/// after a power-off publication stays closed until another firmware runs.
unsafe extern "C" fn sleep_restore_noirq(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    let ret = unsafe { crate::driver::sleep_resume_noirq(dev) };
    // SAFETY: Called by the PM core with a bound GPU device.
    if let Some(gpu) = unsafe { sleep_gpu(dev) } {
        gpu.hib_restore_contain();
    }
    ret
}

unsafe extern "C" fn sleep_restore(dev: *mut bindings::device) -> core::ffi::c_int {
    // SAFETY: Called by the PM core with a bound GPU device.
    if let Some(gpu) = unsafe { sleep_gpu(dev) } {
        gpu.hib_restore(&|| (), &|| ());
    }
    0
}

static SLEEP_OPS: SleepOps = SleepOps(bindings::dev_pm_ops {
    prepare: Some(sleep_prepare),
    complete: Some(sleep_complete),
    suspend_noirq: Some(sleep_suspend_noirq),
    resume_noirq: Some(crate::driver::sleep_resume_noirq),
    freeze: Some(sleep_freeze),
    freeze_noirq: Some(sleep_freeze_noirq),
    thaw_noirq: Some(crate::driver::sleep_resume_noirq),
    thaw: Some(sleep_thaw),
    poweroff: Some(sleep_poweroff),
    poweroff_noirq: Some(sleep_freeze_noirq),
    restore_noirq: Some(sleep_restore_noirq),
    restore: Some(sleep_restore),
    // SAFETY: All-zero is the absence of every other callback.
    ..unsafe { core::mem::zeroed() }
});

unsafe extern "C" fn sleep_post_suspend(dev: *mut bindings::device) {
    // SAFETY: Called by the PM notifier while `dev` is bound.
    if let Some(gpu) = unsafe { sleep_gpu(dev) } {
        gpu.sleep_dark_finish();
        gpu.shared.hib_cold_start();
    }
}

pub(super) fn register_pm_notify(shared: &Shared) -> Result {
    // SAFETY: `dev` is the live GPU device; devm unregisters on unbind.
    kernel::error::to_result(unsafe {
        asahi_g16_register_pm_notify(shared.dev.as_raw().cast(), sleep_post_suspend)
    })?;
    shared.pm_notified.store(true, Ordering::Release);
    Ok(())
}

/// The G16 driver's sleep callbacks.
pub(super) fn ops() -> &'static bindings::dev_pm_ops {
    &SLEEP_OPS.0
}
