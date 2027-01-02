// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple T8140 AOP audio service power management, serializer domains, and sleep.
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

use core::ptr;

use kernel::{
    bindings,
    device,
    error::from_err_ptr,
    prelude::*,
    regulator::{
        self,
        Regulator, //
    },
    sync::atomic::{
        Atomic,
        AtomicFlag,
        Relaxed, //
    },
    workqueue::Work, //
};

use super::{
    protocol::{
        le_u32, AudioGetDeviceProp, AudioSetDeviceProp, PowerRequest, AUDIO_DEV_SPKR,
        POWER_STATE_IDLE, POWER_STATE_RUN, PROP_OUTPUT_MUTE, PROP_POWER_REQUEST, PROP_POWER_STATE,
        SPKR_POWER_STATE_PW0, SPKR_POWER_STATE_PWRD,
    },
    SndSocT8140AopData,
};

/// The fabric comes up some tens to hundreds of milliseconds after the
/// low-power microphone is asked to run (45–200 ms measured at boot); its
/// first report proves the stream, and so the fabric, is up. Wait for it
/// before the first leaf request so that request does not time out, and
/// log, in the PMGR driver.
const FABRIC_RAISE_TIMEOUT_MS: u32 = 500;

/// A named power domain of this device (`dev_pm_domain_attach_by_name()`):
/// the virtual device the PM core hands out for one of several domains,
/// runtime-powered around the streams that need it and detached when the
/// driver data goes away.
pub(super) struct PowerDomain {
    dev: ptr::NonNull<bindings::device>,
    name: &'static str,
}

// SAFETY: the virtual domain device belongs to the PM core, which serializes
// its runtime-PM state itself; this handle only passes the pointer to the
// runtime-PM calls, which may be made from any thread, until `Drop` detaches
// it after the last user is gone.
unsafe impl Send for PowerDomain {}
// SAFETY: as for `Send`; a shared `PowerDomain` exposes nothing but those
// calls.
unsafe impl Sync for PowerDomain {}

impl PowerDomain {
    /// Attaches the domain named `name`; `Ok(None)` when the device has no
    /// domain of that name.
    pub(super) fn attach(
        dev: &device::Device,
        name: &'static str,
        dt_name: &'static CStr,
    ) -> Result<Option<Self>> {
        // SAFETY: `dev` is live for the call and `dt_name` is NUL-terminated.
        let pd = from_err_ptr(unsafe {
            bindings::dev_pm_domain_attach_by_name(dev.as_raw(), dt_name.as_char_ptr())
        })?;
        Ok(ptr::NonNull::new(pd).map(|dev| PowerDomain { dev, name }))
    }

    /// Takes a runtime-PM reference on the domain.
    ///
    /// A single request: on the always-on fabric it succeeds at once; when it
    /// times out, [`SndSocT8140AopData::power_up_raising`] retries it inside
    /// [`SndSocT8140AopData::with_fabric_raised`], after the low-power
    /// microphone's first report has proven the fabric up. A failed resume
    /// leaves the virtual domain device in the runtime-PM error state, where
    /// every later request fails with EINVAL; balance the usage count and clear
    /// that state so a later open can try again.
    fn get(&self) -> Result<()> {
        // SAFETY: the domain device stays attached for the lifetime of `self`.
        let rc = unsafe { bindings::pm_runtime_get_sync(self.dev.as_ptr()) };
        if rc >= 0 {
            return Ok(());
        }
        // SAFETY: as above; a failed resume still took the usage count.
        unsafe { bindings::pm_runtime_put_noidle(self.dev.as_ptr()) };
        // SAFETY: as above; the device is suspended from runtime PM's point
        // of view once the failed resume has been undone. Clearing the error
        // state lets a later open try again after a failure here.
        unsafe {
            bindings::__pm_runtime_set_status(
                self.dev.as_ptr(),
                bindings::rpm_status_RPM_SUSPENDED as u32,
            )
        };
        Err(Error::from_errno(rc))
    }

    /// Drops a reference taken by [`Self::get`].
    fn put(&self) {
        // SAFETY: the domain device stays attached for the lifetime of `self`.
        unsafe { bindings::pm_runtime_put_sync(self.dev.as_ptr()) };
    }
}

impl Drop for PowerDomain {
    fn drop(&mut self) {
        // SAFETY: attached in `attach`; the driver data that owns this handle
        // is dropped only after every stream, and with it every `get`, has
        // been balanced by a `put`.
        unsafe { bindings::dev_pm_domain_detach(self.dev.as_ptr(), true) };
    }
}

/// One firmware audio service driven as an ASoC back-end (or, for the
/// microphone array, by its own PCM): attached once, requested into `pw0 `
/// (idle) at startup and `pwrd` (running) when the stream starts, back to
/// `pw0 ` at shutdown, with its serializer's PMGR leaves runtime-powered for
/// the stream's lifetime.
pub(super) struct Service {
    dev_id: u32,
    name: &'static str,
    /// Request sequence of the property 202 messages.
    sequence: Atomic<u32>,
    /// In `pwrd`.
    running: AtomicFlag,
}

impl Service {
    pub(super) const fn new(dev_id: u32, name: &'static str) -> Service {
        Service {
            dev_id,
            name,
            sequence: Atomic::new(0),
            running: AtomicFlag::new(false),
        }
    }
}

/// The holders of the low-power microphone's `runn` state: its own PCM
/// while prepared, and every service startup that raises the fabric.
pub(super) struct LpaiRun {
    pub(super) users: u32,
    /// `runn` is the last state the firmware confirmed.
    pub(super) running: bool,
}

/// Try powering serializer leaves directly before raising the fabric via `lpai`.
///
/// The T8140 audio fabric parents (`audio_a`, `audio_fr`, `audio_p`,
/// `audio_leap_a`, `audio_leap_c`) are marked `apple,always-on` in DT and
/// restored on sleep wake by `apple-pmgr-pwrstate`, so ordinary opens find the
/// fabric already up. Fall back to the `lpai` raise only when a leaf times out.
pub(super) fn power_up_with_fallback(
    direct: impl FnOnce() -> Result<()>,
    raised: impl FnOnce() -> Result<()>,
) -> Result<()> {
    match direct() {
        Ok(()) => Ok(()),
        Err(e) if e == ETIMEDOUT => raised(),
        Err(e) => Err(e),
    }
}

impl SndSocT8140AopData {
    /// Takes a reference on the low-power microphone's `runn` state,
    /// requesting it for the first holder.
    ///
    /// The PCM and the fabric raises share the stream, and every power
    /// request is checked against the state the firmware reports back: a
    /// raise that returns lpai to `idle` while another service starts up
    /// makes that one read `idle` after requesting `runn`, and idles a
    /// capture the PCM just started.  So they count their holds here and
    /// only the first and last holder change the state.
    pub(super) fn lpai_run_get(&self) -> Result<()> {
        let mut run = self.lpai_run.lock();
        if !run.running {
            self.reported.store(false, Relaxed);
            // A first report of an earlier run that nobody waited for.
            while self.first_report.try_wait_for_completion() {}
            self.set_power(POWER_STATE_RUN)?;
            run.running = true;
        }
        run.users += 1;
        Ok(())
    }

    /// Drops a reference taken by [`Self::lpai_run_get`], returning lpai to
    /// `idle` after the last holder.  If that fails, the next holder finds
    /// it still running.
    pub(super) fn lpai_run_put(&self) -> Result<()> {
        let mut run = self.lpai_run.lock();
        run.users -= 1;
        if run.users == 0 && run.running {
            self.set_power(POWER_STATE_IDLE)?;
            run.running = false;
        }
        Ok(())
    }

    /// Retries the `idle` a failed [`Self::lpai_run_put`] left undone,
    /// returning whether lpai is idle now.
    pub(super) fn lpai_idle(&self) -> bool {
        let mut run = self.lpai_run.lock();
        if run.running && run.users == 0 && self.set_power(POWER_STATE_IDLE).is_ok() {
            run.running = false;
        }
        !run.running
    }

    // ---- the back-end services ----

    /// Property 202 with the service's sequence and a 24 MHz timestamp;
    /// `pw0 ` is confirmed through property 200 like the native host does.
    fn service_set_power(&self, svc: &Service, state: u32) -> Result<()> {
        let sequence = svc.sequence.fetch_add(1, Relaxed).wrapping_add(1);
        let req = PowerRequest::new(svc.dev_id, sequence, state, 0)?;
        let ret = self.epic_wrapped_call(&AudioSetDeviceProp::new(
            svc.dev_id,
            PROP_POWER_REQUEST,
            req,
        ))?;
        if ret != 0 {
            dev_err!(
                self.dev,
                "{} power request {:#x} rejected: {:#x}\n",
                svc.name,
                state,
                ret
            );
            return Err(EIO);
        }
        if state == SPKR_POWER_STATE_PW0 {
            let ret = self
                .epic_wrapped_call_ret(&AudioGetDeviceProp::new(svc.dev_id, PROP_POWER_STATE), 8)?;
            let now = le_u32(&ret, 4)?;
            if now != state {
                dev_err!(
                    self.dev,
                    "{} power state {:#x} after requesting {:#x}\n",
                    svc.name,
                    now,
                    state
                );
                return Err(EIO);
            }
        }
        Ok(())
    }

    /// Runtime-power serializer leaves, parents first.  A leaf that fails to
    /// power up fails the stream; recovering a domain from that state is the
    /// power-domain driver's business, not a consumer's.
    fn power_up_leaves(
        &self,
        name: &str,
        pds: &[&Option<PowerDomain>],
        log_timeout: bool,
    ) -> Result<()> {
        for (i, slot) in pds.iter().enumerate() {
            let Some(pd) = slot else {
                dev_err!(self.dev, "{}: power domain not attached\n", name);
                self.power_down(&pds[..i]);
                return Err(ENODEV);
            };
            if let Err(e) = pd.get() {
                if log_timeout || e != ETIMEDOUT {
                    dev_err!(
                        self.dev,
                        "{}: power domain {} did not power up: {:?}\n",
                        name,
                        pd.name,
                        e
                    );
                }
                self.power_down(&pds[..i]);
                return Err(e);
            }
        }
        Ok(())
    }

    fn power_up(&self, name: &str, pds: &[&Option<PowerDomain>]) -> Result<()> {
        self.power_up_leaves(name, pds, true)
    }

    /// Release leaves powered by [`Self::power_up`], children first.
    pub(super) fn power_down(&self, pds: &[&Option<PowerDomain>]) {
        for pd in pds.iter().rev().filter_map(|pd| pd.as_ref()) {
            pd.put();
        }
    }

    /// Back-end startup: attach the service, `pw0 `, then power its leaves.
    ///
    /// The firmware owns the audio fabric and power-gates it (`audio_p` and
    /// the LEAP domains under it) whenever none of its services is held in
    /// `pw0 ` or `pwrd`, for instance after a low-power microphone capture.
    /// Requesting `pw0 ` first brings the fabric back; only then can the
    /// serializer leaves under it be powered from the AP side, otherwise the
    /// PMGR reports the parent off and the leaf request never completes.
    fn service_startup(&self, svc: &Service, pds: &[&Option<PowerDomain>]) -> Result<()> {
        self.attach_device(svc.dev_id, svc.name)?;
        self.service_set_power(svc, SPKR_POWER_STATE_PW0)?;
        self.power_up_raising(svc.name, pds)?;
        svc.running.store(false, Relaxed);
        Ok(())
    }

    /// [`Self::power_up`], falling back to raising the fabric through `lpai`
    /// only if a leaf times out.
    ///
    /// The audio fabric parents (`audio_a`, `audio_fr`, `audio_p`,
    /// `audio_leap_a`, `audio_leap_c`) are marked `apple,always-on` in DT and
    /// restored on sleep wake by `apple-pmgr-pwrstate`, so ordinary opens find
    /// the fabric already up and direct leaf power-up succeeds immediately
    /// without blocking ~70 ms on `lpai`'s first report. Keeping the `lpai`
    /// raise on `ETIMEDOUT` preserves recovery if the fabric is ever gated.
    fn power_up_raising(&self, name: &str, pds: &[&Option<PowerDomain>]) -> Result<()> {
        power_up_with_fallback(
            || self.power_up_leaves(name, pds, false),
            || self.with_fabric_raised(|| self.power_up(name, pds)),
        )
    }

    /// Raise the audio fabric the firmware gated. A service's `pw0 ` request
    /// does not do that (measured: `audio_p` stays gated for the whole leaf
    /// retry window), only a running stream does, after which a service in
    /// `pw0 ` keeps it up only while its stream runs. The low-power
    /// microphone is attached for the firmware's lifetime, so hold it in
    /// `runn` around `f`, once its first report has arrived.
    fn with_fabric_raised<R>(&self, f: impl FnOnce() -> Result<R>) -> Result<R> {
        self.lpai_run_get()?;
        if !self.reported.load(Relaxed) {
            let timeout = kernel::time::msecs_to_jiffies(FABRIC_RAISE_TIMEOUT_MS);
            if self.first_report.wait_for_completion_timeout(timeout) {
                // Hand the report on to a raise waiting beside this one; the
                // next run request drops it.
                self.first_report.complete();
            } else {
                dev_warn!(self.dev, "lpai: no report while raising the fabric\n");
            }
        }
        let ret = f();
        if let Err(e) = self.lpai_run_put() {
            dev_warn!(
                self.dev,
                "lpai: unable to idle after raising the fabric: {:?}\n",
                e
            );
        }
        ret
    }

    /// `pwrd`: the firmware starts the serializer clocks and the stream.
    fn service_run(&self, svc: &Service) -> Result<()> {
        if svc.running.load(Relaxed) {
            return Ok(());
        }
        self.service_set_power(svc, SPKR_POWER_STATE_PWRD)?;
        svc.running.store(true, Relaxed);
        Ok(())
    }

    /// Back-end shutdown: `pw0 ` if running, then the leaves.
    fn service_shutdown(&self, svc: &Service, pds: &[&Option<PowerDomain>]) {
        if svc.running.load(Relaxed) {
            if let Err(e) = self.service_set_power(svc, SPKR_POWER_STATE_PW0) {
                dev_err!(self.dev, "{}: pw0 failed: {:?}\n", svc.name, e);
            }
            svc.running.store(false, Relaxed);
        }
        self.power_down(pds);
    }

    // ---- 3.5 mm jack: cout (MCA1, base-ns TX2) and cin (the headset
    // microphone, base-ns RX2), one MCA1 power reference per open direction ----

    fn jack_service(&self, playback: bool) -> &Service {
        if playback {
            &self.cout
        } else {
            &self.cin
        }
    }

    pub(super) fn jack_startup(&self, playback: bool) -> Result<()> {
        self.service_startup(self.jack_service(playback), &[&self.pd_mca1])
    }

    /// pwrd starts the MCA1 clocks; the codec's PLL locks to them when ASoC
    /// unmutes it right after this.
    pub(super) fn jack_prepare(&self, playback: bool) -> Result<()> {
        self.service_run(self.jack_service(playback))
    }

    pub(super) fn jack_shutdown(&self, playback: bool) {
        self.service_shutdown(self.jack_service(playback), &[&self.pd_mca1])
    }

    // ---- speaker tap: the native SpeakerTap, base-ns RX1 under the tap
    // service on MCA0.  The words the amplifier receives come back on this
    // stream (the card's "Speaker Sense" capture): it observes the serial
    // data after the copy-time gain, it senses no current or voltage. ----

    pub(super) fn sense_startup(&self) -> Result<()> {
        self.service_startup(&self.tap, &[&self.pd_mca0])
    }

    pub(super) fn sense_prepare(&self) -> Result<()> {
        self.service_run(&self.tap)
    }

    pub(super) fn sense_shutdown(&self) {
        self.service_shutdown(&self.tap, &[&self.pd_mca0])
    }

    // ---- the high-quality microphone array: the hpai service feeding
    // leap-s ADMAC RX0.  The host holds its RX0 leaf and the shared LEAP MCA
    // domain while the firmware service owns the microphone fabric. ----

    /// The array's LEAP leaves: its own RX0 channel leaf, plus the LEAP MCA
    /// the speaker path also holds.
    fn hpai_domains(&self) -> [&Option<PowerDomain>; 2] {
        [&self.pd_rx0, &self.pd_leap_mca]
    }

    pub(super) fn hpai_startup(&self) -> Result<()> {
        self.service_startup(&self.hpai, &self.hpai_domains())
    }

    /// The array's start (`pwrd`), from the system workqueue right after
    /// trigger START.  Started earlier, from prepare, the LEAP produces into
    /// a ring the ADMAC is not servicing yet and the capture is noise from
    /// then on; started here, the DMA is already running.
    pub(super) fn hpai_go(&self) -> Result<()> {
        if !self.hpai_want_run.load(Relaxed) || self.hpai.running.load(Relaxed) {
            return Ok(());
        }
        if !self.hpai_gate.admitted() {
            return Err(EPERM);
        }
        // As macOS does: the rail, then the stream. A failed start drops it again.
        let supply = Regulator::<regulator::Enabled>::get(&self.dev, c"mic")?;
        self.service_run(&self.hpai)?;
        *self.hpai_supply.lock() = Some(supply);
        Ok(())
    }

    /// Called from sleeping close paths: a queued start must finish before
    /// the service is retired.
    pub(super) fn flush_hpai_start(&self) {
        self.hpai_want_run.store(false, Relaxed);
        // SAFETY: the work item lives in `self` for the driver's lifetime;
        // flushing waits for a queued `hpai_go` to finish.
        unsafe { bindings::flush_work(Work::raw_get(&self.hpai_start_work)) };
    }

    /// `pw0 ` if running.  Unlike [`Self::service_stop`], a failed stop
    /// leaves the service marked running, so the indicator stays.
    pub(super) fn hpai_stop(&self) -> bool {
        if !self.hpai.running.load(Relaxed) {
            return true;
        }
        match self.service_set_power(&self.hpai, SPKR_POWER_STATE_PW0) {
            Ok(()) => {
                self.hpai.running.store(false, Relaxed);
                true
            }
            Err(e) => {
                dev_err!(self.dev, "hpai: pw0 failed: {:?}\n", e);
                false
            }
        }
    }

    pub(super) fn hpai_shutdown(&self) {
        self.flush_hpai_start();
        let stopped = self.hpai_stop();
        self.service_shutdown(&self.hpai, &self.hpai_domains());
        // As macOS does: the stream's stop, then the rail.
        *self.hpai_supply.lock() = None;
        self.hpai_gate.release(&self.dev, stopped);
    }

    // ---- internal speakers: the spkr service on LEAP TX0 (leap-ns ADMAC
    // channel 0); the leaves are tx0 (-> leap_c -> leap_a -> audio_fr ->
    // audio_a), leap_mca (-> audio_p) and the MCA0 serializer the LEAP
    // drives the amplifiers through -- shared with the tap capture, so
    // both hold it and neither can power it off under the other ----

    /// Output mute (property 700) is independent of the amplifier's SD_MODE;
    /// the amplifier stays off across a failure here.
    fn spkr_set_mute(&self, muted: bool) -> Result<()> {
        let ret = self.epic_wrapped_call(&AudioSetDeviceProp::new(
            AUDIO_DEV_SPKR,
            PROP_OUTPUT_MUTE,
            u32::from(muted),
        ))?;
        if ret != 0 {
            dev_err!(self.dev, "speaker mute request rejected: {:#x}\n", ret);
            return Err(EIO);
        }
        Ok(())
    }

    pub(super) fn spkr_domains(&self) -> [&Option<PowerDomain>; 3] {
        [&self.pd_tx0, &self.pd_leap_mca, &self.pd_mca0]
    }

    pub(super) fn spkr_startup(&self) -> Result<()> {
        self.service_startup(&self.spkr, &self.spkr_domains())?;
        self.spkr_be_up.store(true, Relaxed);
        Ok(())
    }

    /// Powers the speaker leaves for the front-end.
    ///
    /// DPCM starts the back-end before it opens the front-end, both under
    /// the card's PCM mutex.  While the back-end holds the leaves they are
    /// up, and so is the fabric under them: prepare and trigger use them
    /// without a raise.  So the front-end's references need no raise of
    /// their own; raising again cost a second low-power microphone report
    /// (about 70 ms) on every speaker open.  Without a started back-end,
    /// raise as before.
    pub(super) fn spkr_leaves_up(&self) -> Result<()> {
        if self.spkr_be_up.load(Relaxed) {
            self.power_up(self.spkr.name, &self.spkr_domains())
        } else {
            self.power_up_raising(self.spkr.name, &self.spkr_domains())
        }
    }

    /// A PCM underrun stops the DMA without closing the back-end, so the
    /// service may still be in `pwrd` when the stream is prepared again.
    /// Retire that run here so the next trigger queues a fresh `pwrd` and
    /// unmute once the DMA has restarted.
    pub(super) fn spkr_prepare(&self) -> Result<()> {
        self.flush_spkr_start();
        if !self.spkr.running.load(Relaxed) {
            return Ok(());
        }
        self.spkr_set_mute(true)?;
        self.service_set_power(&self.spkr, SPKR_POWER_STATE_PW0)?;
        self.spkr.running.store(false, Relaxed);
        Ok(())
    }

    /// Speaker stream start, from the system workqueue right after trigger
    /// START: the DMA must be running before pwrd starts the LEAP consuming
    /// (issued from prepare, before the DMA, the wire stays silent), then the
    /// firmware unmute, the value observed on the bus once the amplifier
    /// output is enabled.
    pub(super) fn spkr_go(&self) -> Result<()> {
        if !self.spkr_want_run.load(Relaxed) || self.spkr.running.load(Relaxed) {
            return Ok(());
        }
        self.service_run(&self.spkr)?;
        if let Err(e) = self.spkr_set_mute(false) {
            let _ = self.service_set_power(&self.spkr, SPKR_POWER_STATE_PW0);
            self.spkr.running.store(false, Relaxed);
            return Err(e);
        }
        Ok(())
    }

    /// `pw0 ` if running; the leaves stay with the stream.
    fn service_stop(&self, svc: &Service) {
        if svc.running.load(Relaxed) {
            if let Err(e) = self.service_set_power(svc, SPKR_POWER_STATE_PW0) {
                dev_err!(self.dev, "{}: pw0 failed: {:?}\n", svc.name, e);
            }
            svc.running.store(false, Relaxed);
        }
    }

    /// Before any device suspends: stop what the firmware runs for the card's
    /// microphones and release their privacy indicators ahead of async display
    /// suspend. Each one's next prepare asks for admission again.
    pub(super) fn sleep_stop_mics(&self) {
        if self.powered.xchg(false, Relaxed) {
            let stopped = self.lpai_run_put();
            if let Err(e) = &stopped {
                dev_err!(self.dev, "unable to return lpai to idle: {:?}\n", e);
            }
            self.lpai_gate.release(&self.dev, stopped.is_ok());
        }
        self.flush_hpai_start();
        // Not service_stop(): a failed `pw0 ` must leave the array marked
        // running, so its next prepare retries the stop before readmission.
        let stopped = self.hpai_stop();
        *self.hpai_supply.lock() = None;
        self.hpai_gate.release(&self.dev, stopped);
    }

    /// During device suspend: nothing the firmware runs may outlast the sound
    /// card's speaker and jack back-ends, whose DMA stops with the sleep. Each
    /// one's next prepare or start asks for it again.
    pub(super) fn sleep_stop_streams(&self) {
        if let Err(e) = self.spkr_prepare() {
            dev_err!(self.dev, "spkr: stop failed: {:?}\n", e);
        }
        self.service_stop(&self.tap);
        self.service_stop(&self.cout);
        self.service_stop(&self.cin);
    }

    /// Called from sleeping prepare/shutdown paths while ALSA serializes
    /// this stream: a queued start must finish before the mute and pw0.
    pub(super) fn flush_spkr_start(&self) {
        self.spkr_want_run.store(false, Relaxed);
        // SAFETY: the work item lives in `self` for the driver's lifetime;
        // flushing waits for a queued `spkr_go` to finish.
        unsafe { bindings::flush_work(Work::raw_get(&self.spkr_start_work)) };
    }

    /// Speaker back-end shutdown: mute, then the service; the amplifier is
    /// already off (codec trigger STOP) and a queued start was flushed.
    pub(super) fn spkr_shutdown(&self) {
        self.spkr_be_up.store(false, Relaxed);
        self.flush_spkr_start();
        if self.spkr.running.load(Relaxed) {
            if let Err(e) = self.spkr_set_mute(true) {
                dev_err!(self.dev, "spkr: mute failed: {:?}\n", e);
            }
        }
        self.service_shutdown(&self.spkr, &self.spkr_domains());
    }
}
