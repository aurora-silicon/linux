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
    new_mutex,
    prelude::*,
    regulator::{
        self,
        Regulator, //
    },
    sync::{
        atomic::{
            Acquire,
            Atomic,
            AtomicFlag,
            Full,
            Relaxed,
            Release, //
        },
        Mutex, //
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

    /// Marks the underlying PMGR domain as sleep-driver-owned so genpd noirq
    /// resume does not try to power it up while AOP holds the audio fabric off.
    pub(super) fn set_sleep_driver_owned(&self) {
        #[cfg(CONFIG_APPLE_PMGR_PWRSTATE)]
        // SAFETY: `self.dev` is live and attached to the power domain.
        let _ = unsafe { bindings::apple_pmgr_ps_set_sleep_driver_owned(self.dev.as_ptr()) };
    }

    /// Finishes a noirq wake power-on that was deferred for a stream held open
    /// across system sleep.
    pub(super) fn resume_deferred(&self) -> Result<()> {
        #[cfg(CONFIG_APPLE_PMGR_PWRSTATE)]
        {
            // SAFETY: `self.dev` is live and attached to the power domain.
            let rc = unsafe { bindings::apple_pmgr_ps_resume_deferred(self.dev.as_ptr()) };
            if rc < 0 && rc != EOPNOTSUPP.to_errno() {
                return Err(Error::from_errno(rc));
            }
        }
        Ok(())
    }

    /// Takes a runtime-PM reference on the domain.
    ///
    /// A single request: on the always-on fabric it succeeds at once; when it
    /// times out, [`SndSocT8140AopData::service_acquire_with`] retries it inside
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

/// Whether the running device tree leaves one or more ADMAC leaf power domains
/// (`base-ns`, `leap-ns`, `leap-s`) on the ADMAC nodes instead of `aop_audio`.
pub(super) fn has_legacy_admac_pds(base_ns: bool, leap_ns: bool, leap_s: bool) -> bool {
    !(base_ns && leap_ns && leap_s)
}

/// Visits every DT power-domain node attached directly to any DMA controller
/// referenced by `dev`'s `dmas` property.
///
/// On legacy DTBs that keep `ps_audio_{base_ns,leap_ns,leap_s}_a` directly on
/// the ADMAC nodes rather than on `aop_audio`, this locates those leaf PMGR
/// nodes from `aop_t8140` without affecting non-AOP SIO/display ADMACs.
#[cfg(CONFIG_OF)]
fn for_each_dma_power_domain(
    dev: &device::Device,
    mut f: impl FnMut(*mut bindings::device_node) -> Result<()>,
) -> Result<()> {
    // SAFETY: `dev` is live for the call; `of_node` stays valid while bound.
    let np = unsafe { (*dev.as_raw()).of_node };
    if np.is_null() {
        return Ok(());
    }
    for idx in 0i32.. {
        let mut dma_args: bindings::of_phandle_args = pin_init::zeroed();
        // SAFETY: `np` is valid, strings are NUL-terminated, and `dma_args` is
        // initialized.
        let rc = unsafe {
            bindings::__of_parse_phandle_with_args(
                np,
                c"dmas".as_char_ptr(),
                c"#dma-cells".as_char_ptr(),
                -1,
                idx,
                &mut dma_args,
            )
        };
        if rc < 0 {
            break;
        }
        let mut res = Ok(());
        for pd_idx in 0i32.. {
            let mut pd_args: bindings::of_phandle_args = pin_init::zeroed();
            // SAFETY: `dma_args.np` holds a refcount from the parse above.
            let pd_rc = unsafe {
                bindings::__of_parse_phandle_with_args(
                    dma_args.np,
                    c"power-domains".as_char_ptr(),
                    c"#power-domain-cells".as_char_ptr(),
                    -1,
                    pd_idx,
                    &mut pd_args,
                )
            };
            if pd_rc < 0 {
                break;
            }
            res = f(pd_args.np);
            // SAFETY: balances the refcount acquired by
            // `__of_parse_phandle_with_args`.
            unsafe { bindings::of_node_put(pd_args.np) };
            if res.is_err() {
                break;
            }
        }
        // SAFETY: balances the refcount acquired by
        // `__of_parse_phandle_with_args`.
        unsafe { bindings::of_node_put(dma_args.np) };
        res?;
    }
    Ok(())
}

#[cfg(not(CONFIG_OF))]
fn for_each_dma_power_domain(
    _dev: &device::Device,
    _f: impl FnMut(*mut bindings::device_node) -> Result<()>,
) -> Result<()> {
    Ok(())
}

/// Marks ADMAC leaf power domains found on legacy DTBs sleep-driver-owned so
/// genpd noirq resume does not attempt to power them on while AOP holds the
/// upstream audio fabric off.
pub(super) fn mark_legacy_admac_sleep_driver_owned(dev: &device::Device) -> Result<()> {
    for_each_dma_power_domain(dev, |pd_np| {
        #[cfg(CONFIG_APPLE_PMGR_PWRSTATE)]
        {
            // SAFETY: `pd_np` is a live device-tree node reference held for
            // the duration of this callback.
            let rc = unsafe { bindings::apple_pmgr_ps_set_sleep_driver_owned_node(pd_np) };
            if rc == EPROBE_DEFER.to_errno() {
                return Err(EPROBE_DEFER);
            }
            if rc < 0
                && rc != EINVAL.to_errno()
                && rc != ENODEV.to_errno()
                && rc != EOPNOTSUPP.to_errno()
            {
                dev_warn!(
                    dev,
                    "unable to mark legacy ADMAC power domain sleep-driver-owned: {}\n",
                    rc
                );
            }
        }
        #[cfg(not(CONFIG_APPLE_PMGR_PWRSTATE))]
        let _ = pd_np;
        Ok(())
    })
}

/// Synchronously runtime-suspend an ADMAC device after releasing a channel.
///
/// On legacy DTBs where the ADMAC node owns its leaf power domain,
/// `apple-admac` uses a 100 ms autosuspend delay; bypassing that delay ensures
/// the ADMAC IRQ and leaf power domain go down while AOP still holds the audio
/// fabric up. On current DTBs (`pm_domain == NULL`) or when another channel on
/// the same controller is still open, this is a benign no-op (`1` / `-EAGAIN`).
fn suspend_dma_device(dma_dev: *mut bindings::device) {
    if dma_dev.is_null() {
        return;
    }
    #[cfg(CONFIG_PM)]
    // SAFETY: caller holds a `get_device()` reference on `dma_dev`.
    let _ = unsafe { bindings::__pm_runtime_suspend(dma_dev, 0) };
    // SAFETY: balances the `get_device()` taken before releasing the channel.
    unsafe { bindings::put_device(dma_dev) };
}

/// Mark `chan` lost, release it, and synchronously runtime-suspend its ADMAC
/// controller before the caller drops the AOP service power hold.
///
/// # Safety
///
/// `chan` must be a live, stopped DMA channel owned by the caller.
pub(super) unsafe fn release_dma_chan_and_suspend(chan: *mut bindings::dma_chan) {
    if chan.is_null() {
        return;
    }
    // SAFETY: by caller's contract, `chan` is live and stopped.
    let dma_dev = unsafe {
        bindings::apple_admac_chan_lost(chan);
        let dev = if (*chan).device.is_null() {
            ptr::null_mut()
        } else {
            (*(*chan).device).dev
        };
        bindings::get_device(dev)
    };
    // SAFETY: `chan` was owned by the caller and is released once here.
    unsafe { bindings::dma_release_channel(chan) };
    suspend_dma_device(dma_dev);
}

/// Mark a dmaengine substream's channel lost, close and release it, and
/// synchronously runtime-suspend its ADMAC controller before dropping the AOP
/// service power hold.
///
/// # Safety
///
/// `substream` must be a live dmaengine-backed ALSA substream being closed.
pub(super) unsafe fn close_pcm_chan_and_suspend(
    substream: *mut bindings::snd_pcm_substream,
) -> i32 {
    // SAFETY: by caller's contract, `substream` is live.
    let chan = unsafe { bindings::snd_dmaengine_pcm_get_chan(substream) };
    let dma_dev = if !chan.is_null() {
        // SAFETY: `chan` is live and stopped in close.
        unsafe {
            bindings::apple_admac_chan_lost(chan);
            let dev = if (*chan).device.is_null() {
                ptr::null_mut()
            } else {
                (*(*chan).device).dev
            };
            bindings::get_device(dev)
        }
    } else {
        ptr::null_mut()
    };
    // SAFETY: by caller's contract, `substream` is live and dmaengine-backed.
    let ret = unsafe { bindings::snd_dmaengine_pcm_close_release_chan(substream) };
    suspend_dma_device(dma_dev);
    ret
}

/// Power-state reference count of a firmware audio service: the first holder
/// raises `pw0 `, and the last holder drops back to `idle`.
pub(super) struct ServiceUsers {
    pub(super) count: u32,
}

impl ServiceUsers {
    pub(super) const fn new() -> Self {
        Self { count: 0 }
    }

    pub(super) fn get(&mut self, raise: impl FnOnce() -> Result<()>) -> Result<bool> {
        let raised = if self.count == 0 {
            raise()?;
            true
        } else {
            false
        };
        self.count += 1;
        Ok(raised)
    }

    pub(super) fn put(&mut self, idle: impl FnOnce()) -> bool {
        if self.count == 0 {
            return false;
        }
        self.count -= 1;
        if self.count == 0 {
            idle();
        }
        true
    }
}

/// One firmware audio service driven as an ASoC back-end (or, for the
/// microphone array, by its own PCM): attached and raised to `pw0 ` for the
/// first holder (front-end DMA open or back-end startup), `pwrd` while the
/// stream runs, back to `pw0 ` on stop, and returned to `idle` once the last
/// holder closes so AOP can power-gate the audio fabric.
#[pin_data]
pub(super) struct Service {
    dev_id: u32,
    name: &'static str,
    /// Request sequence of the property 202 messages.
    sequence: Atomic<u32>,
    /// In `pwrd`.
    running: AtomicFlag,
    /// Active holders requiring at least `pw0 `; `0 -> 1` raises `pw0 `,
    /// `1 -> 0` drops back to `idle`.
    #[pin]
    users: Mutex<ServiceUsers>,
}

impl Service {
    pub(super) fn new(dev_id: u32, name: &'static str) -> impl PinInit<Service> {
        pin_init!(Service {
            dev_id,
            name,
            sequence: Atomic::new(0),
            running: AtomicFlag::new(false),
            users <- new_mutex!(ServiceUsers::new()),
        })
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
/// While another service is already holding the AOP audio fabric up, ordinary
/// opens find the fabric awake and direct leaf power-up succeeds immediately.
/// Fall back to the `lpai` raise only when a leaf times out.
pub(super) fn power_up_with_fallback<R>(
    direct: impl FnOnce() -> Result<R>,
    raised: impl FnOnce() -> Result<R>,
) -> Result<R> {
    match direct() {
        Ok(v) => Ok(v),
        Err(e) if e == ETIMEDOUT => raised(),
        Err(e) => Err(e),
    }
}

/// Map a legacy-DTB `dma_request_chan()` error on the direct attempt.
///
/// On legacy DTBs where the ADMAC node owns its own leaf power domain
/// (`legacy_admac_pd == true`), `admac_alloc_chan_resources()` runtime-resumes
/// that leaf inside `dma_get_slave_channel()`. If the upstream AOP audio fabric
/// was gated, `apple_pmgr_ps_power_on()` returns `-ETIMEDOUT`, which
/// `dma_get_slave_channel()` discards by returning `NULL` so
/// `dma_request_chan()` reports `-ENODEV`.
///
/// Translate `ENODEV` to `ETIMEDOUT` on the direct attempt (`!log_timeout`) so
/// [`power_up_with_fallback`] retries once inside
/// [`SndSocT8140AopData::with_fabric_raised`]. On the raised retry
/// (`log_timeout == true`), or when `aop_audio` owns the ADMAC leaf directly,
/// keep `ENODEV` unchanged so a genuinely missing channel still logs and fails.
pub(super) fn map_legacy_dma_err(err: Error, legacy_admac_pd: bool, log_timeout: bool) -> Error {
    if legacy_admac_pd && !log_timeout && err == ENODEV {
        ETIMEDOUT
    } else {
        err
    }
}

/// Run the `hpai` close steps in hardware order:
///
/// 1. Stop firmware streaming (`pwrd` -> `pw0 `) and cut the microphone rail
///    while the ADMAC and LEAP leaves are still powered.
/// 2. Release and synchronously runtime-suspend the ADMAC channel before
///    dropping any LEAP leaf or AOP service hold.
/// 3. Power down the AP leaves (`pd_leap_s`, `pd_rx0`, `pd_leap_mca`) and
///    idle `hpai` while `cout` still keeps `audio_p` (`0x40d0`) awake.
/// 4. Release the `cout` hold last so `audio_p` only gates after
///    `audio_leap_mca` (`0x40f8`) is already off.
/// 5. Release the capture privacy indicator once the stop is confirmed.
pub(super) fn run_hpai_close_sequence<R>(
    stop_stream: impl FnOnce() -> bool,
    release_dma: impl FnOnce() -> R,
    release_hpai: impl FnOnce(),
    put_cout: impl FnOnce(),
    release_gate: impl FnOnce(bool),
) -> R {
    let stopped = stop_stream();
    let ret = release_dma();
    release_hpai();
    put_cout();
    release_gate(stopped);
    ret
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
    /// `pw0 ` and `idle` are confirmed through property 200 like the native
    /// host does.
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
        if state == SPKR_POWER_STATE_PW0 || state == POWER_STATE_IDLE {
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

    /// Takes a power reference on `svc`, attaching it and raising `pw0 ` on
    /// the first holder.
    fn service_get(&self, svc: &Service) -> Result<bool> {
        svc.users.lock().get(|| {
            self.attach_device(svc.dev_id, svc.name)?;
            self.service_set_power(svc, SPKR_POWER_STATE_PW0)
        })
    }

    /// Drops a power reference taken by [`Self::service_get`], taking `svc`
    /// back to `idle` once the last holder is gone so AOP can gate the fabric.
    fn service_put(&self, svc: &Service) {
        if !svc.users.lock().put(|| {
            if let Err(e) = self.service_set_power(svc, POWER_STATE_IDLE) {
                dev_err!(self.dev, "{}: idle failed: {:?}\n", svc.name, e);
            }
        }) {
            dev_warn!(self.dev, "{}: unbalanced service_put\n", svc.name);
        }
    }

    /// Runtime-power required serializer leaves and optional ADMAC leaves,
    /// parents first.  A missing required leaf fails with ENODEV; an absent
    /// optional leaf (older DTB where the ADMAC node owns its own domain) is
    /// skipped.
    fn power_up_leaves(
        &self,
        name: &str,
        required: &[&Option<PowerDomain>],
        optional: &[&Option<PowerDomain>],
        log_timeout: bool,
    ) -> Result<()> {
        for (i, slot) in required.iter().enumerate() {
            let Some(pd) = slot else {
                dev_err!(self.dev, "{}: power domain not attached\n", name);
                self.power_down(&required[..i]);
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
                self.power_down(&required[..i]);
                return Err(e);
            }
        }
        for (i, slot) in optional.iter().enumerate() {
            let Some(pd) = slot else {
                continue;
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
                self.power_down(&optional[..i]);
                self.power_down(required);
                return Err(e);
            }
        }
        Ok(())
    }

    /// Release leaves powered by [`Self::power_up_leaves`], children first.
    pub(super) fn power_down(&self, pds: &[&Option<PowerDomain>]) {
        for pd in pds.iter().rev().filter_map(|pd| pd.as_ref()) {
            pd.put();
        }
    }

    /// Acquire a service power hold (`pw0 `), power its AP leaves, and run
    /// `after_leaves` before dropping a cold-open `lpai` fabric raise.
    ///
    /// Running `dma_request_chan()` in `after_leaves` guarantees that on legacy
    /// DTBs (where `apple-admac` owns its own leaf power domain) the ADMAC's
    /// runtime resume happens while `lpai` holds the AOP audio fabric awake.
    fn service_acquire_with<R>(
        &self,
        svc: &Service,
        required: &[&Option<PowerDomain>],
        optional: &[&Option<PowerDomain>],
        after_leaves: impl Fn(bool) -> Result<R>,
    ) -> Result<R> {
        self.service_get(svc)?;
        let try_step = |log_timeout: bool| {
            self.power_up_leaves(svc.name, required, optional, log_timeout)?;
            match after_leaves(log_timeout) {
                Ok(v) => Ok(v),
                Err(e) => {
                    self.power_down(optional);
                    self.power_down(required);
                    Err(e)
                }
            }
        };
        let res = if self.fabric_ready.load(Acquire) == 0 {
            self.with_fabric_raised(|| try_step(true))
        } else {
            power_up_with_fallback(
                || try_step(false),
                || self.with_fabric_raised(|| try_step(true)),
            )
        };
        match res {
            Ok(v) => {
                self.fabric_ready.fetch_add(1, Release);
                Ok(v)
            }
            Err(e) => {
                self.service_put(svc);
                Err(e)
            }
        }
    }

    /// Acquire a service power hold (`pw0 `) and power its AP leaves.
    ///
    /// When no service is currently holding the audio fabric awake
    /// (`fabric_ready == 0`), raise the fabric through `lpai` upfront while
    /// `svc` holds `pw0 ` so AP leaves power on cleanly without hitting a
    /// PMGR timeout.  When another service or paired front/back-end already
    /// holds the fabric up, power leaves directly and keep the `lpai` raise
    /// as a timeout fallback.
    fn service_acquire(
        &self,
        svc: &Service,
        required: &[&Option<PowerDomain>],
        optional: &[&Option<PowerDomain>],
    ) -> Result<()> {
        self.service_acquire_with(svc, required, optional, |_| Ok(()))
    }

    /// Release AP leaves first (while the fabric is still held up by `svc`),
    /// then drop the service power hold (transitioning to `idle` on the last
    /// holder so AOP can gate the audio fabric).
    fn service_release(
        &self,
        svc: &Service,
        required: &[&Option<PowerDomain>],
        optional: &[&Option<PowerDomain>],
    ) {
        self.fabric_ready.fetch_sub(1, Full);
        self.power_down(optional);
        self.power_down(required);
        self.service_put(svc);
    }

    /// Back-end startup: acquire `pw0 ` and power the stream's leaves.
    fn service_startup(
        &self,
        svc: &Service,
        required: &[&Option<PowerDomain>],
        optional: &[&Option<PowerDomain>],
    ) -> Result<()> {
        self.service_acquire(svc, required, optional)?;
        svc.running.store(false, Relaxed);
        Ok(())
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

    /// Back-end shutdown: `pw0 ` if running, then release the leaves and drop
    /// the service hold (idling the service on the last holder).
    fn service_shutdown(
        &self,
        svc: &Service,
        required: &[&Option<PowerDomain>],
        optional: &[&Option<PowerDomain>],
    ) {
        if svc.running.load(Relaxed) {
            if let Err(e) = self.service_set_power(svc, SPKR_POWER_STATE_PW0) {
                dev_err!(self.dev, "{}: pw0 failed: {:?}\n", svc.name, e);
            }
            svc.running.store(false, Relaxed);
        }
        self.service_release(svc, required, optional);
    }

    /// Front-end open: hold the service in `pw0 `, power its ADMAC (and, for
    /// speakers, LEAP serializer) leaves, and request its DMA channel while a
    /// cold-open fabric raise is active.
    pub(super) fn fe_open_chan(
        &self,
        fe: usize,
        playback: bool,
        name: &CStr,
    ) -> Result<*mut bindings::dma_chan> {
        let spkr_domains = self.spkr_domains();
        let (svc, required, admac_pd): (&Service, &[&Option<PowerDomain>], &Option<PowerDomain>) =
            match (fe, playback) {
                (0, true) => (&self.cout, &[], &self.pd_base_ns),
                (0, false) => (&self.cin, &[], &self.pd_base_ns),
                (1, true) => (&self.spkr, &spkr_domains, &self.pd_leap_ns),
                (2, false) => (&self.tap, &[], &self.pd_base_ns),
                _ => return Err(ENODEV),
            };
        let legacy_admac_pd = admac_pd.is_none();
        self.service_acquire_with(svc, required, &[admac_pd], |log_timeout| {
            // SAFETY: the platform device is live and `name` is NUL-terminated.
            from_err_ptr(unsafe {
                bindings::dma_request_chan(self.dev.as_raw(), name.as_char_ptr())
            })
            .map_err(|e| map_legacy_dma_err(e, legacy_admac_pd, log_timeout))
            .inspect_err(|e| {
                if log_timeout || *e != ETIMEDOUT {
                    dev_err!(
                        self.dev,
                        "front-end {}: DMA channel {:?} unavailable: {:?}\n",
                        fe,
                        name,
                        e
                    );
                }
            })
        })
    }

    /// Balances [`Self::fe_open_chan`] after the front-end DMA channel has
    /// been released.
    pub(super) fn fe_close_power(&self, fe: usize, playback: bool) {
        match (fe, playback) {
            (0, true) => self.service_release(&self.cout, &[], &[&self.pd_base_ns]),
            (0, false) => self.service_release(&self.cin, &[], &[&self.pd_base_ns]),
            (1, true) => {
                self.service_release(&self.spkr, &self.spkr_domains(), &[&self.pd_leap_ns])
            }
            (2, false) => self.service_release(&self.tap, &[], &[&self.pd_base_ns]),
            _ => {}
        }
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
        self.service_startup(self.jack_service(playback), &[&self.pd_mca1], &[])
    }

    /// pwrd starts the MCA1 clocks; the codec's PLL locks to them when ASoC
    /// unmutes it right after this.
    pub(super) fn jack_prepare(&self, playback: bool) -> Result<()> {
        self.service_run(self.jack_service(playback))
    }

    pub(super) fn jack_shutdown(&self, playback: bool) {
        self.service_shutdown(self.jack_service(playback), &[&self.pd_mca1], &[])
    }

    // ---- speaker tap: the native SpeakerTap, base-ns RX1 under the tap
    // service on MCA0.  The words the amplifier receives come back on this
    // stream (the card's "Speaker Sense" capture): it observes the serial
    // data after the copy-time gain, it senses no current or voltage. ----

    pub(super) fn sense_startup(&self) -> Result<()> {
        self.service_startup(&self.tap, &[&self.pd_mca0], &[])
    }

    pub(super) fn sense_prepare(&self) -> Result<()> {
        self.service_run(&self.tap)
    }

    pub(super) fn sense_shutdown(&self) {
        self.service_shutdown(&self.tap, &[&self.pd_mca0], &[])
    }

    // ---- the high-quality microphone array: the hpai service feeding
    // leap-s ADMAC RX0.  The host holds its RX0 leaf and the shared LEAP MCA
    // domain while the firmware service owns the microphone fabric. ----

    /// The array's LEAP leaves: the shared LEAP MCA domain, then its own RX0
    /// channel leaf, so teardown powers down the RX0 endpoint before LEAP MCA.
    fn hpai_domains(&self) -> [&Option<PowerDomain>; 2] {
        [&self.pd_leap_mca, &self.pd_rx0]
    }

    /// Acquire `cout` and `hpai` (`pw0 `), power the LEAP and ADMAC leaves,
    /// and request the `hpai` DMA channel while a cold-open fabric raise is
    /// active.
    ///
    /// AOP's `hpai` service alone keeps only the LEAP branch (`audio_leap_a` /
    /// `audio_leap_c`) awake; it does not hold `audio_p` (`0x40d0`) up.
    /// Because `audio_leap_mca` (`0x40f8`) is a child of `audio_p`, hold
    /// `cout` in `pw0 ` across the `hpai` lifetime so `audio_p` stays powered
    /// until `pd_leap_mca` has powered off cleanly.
    pub(super) fn hpai_open_chan(&self) -> Result<*mut bindings::dma_chan> {
        let legacy_admac_pd = self.pd_leap_s.is_none();
        self.service_get(&self.cout)?;
        let chan = match self.service_acquire_with(
            &self.hpai,
            &self.hpai_domains(),
            &[&self.pd_leap_s],
            |log_timeout| {
                // SAFETY: the platform device is live and the channel name is
                // NUL-terminated.
                from_err_ptr(unsafe {
                    bindings::dma_request_chan(self.dev.as_raw(), c"hpai".as_char_ptr())
                })
                .map_err(|e| map_legacy_dma_err(e, legacy_admac_pd, log_timeout))
                .inspect_err(|e| {
                    if log_timeout || *e != ETIMEDOUT {
                        dev_err!(self.dev, "hpai: DMA channel unavailable: {:?}\n", e);
                    }
                })
            },
        ) {
            Ok(chan) => chan,
            Err(e) => {
                self.service_put(&self.cout);
                return Err(e);
            }
        };
        self.hpai.running.store(false, Relaxed);
        Ok(chan)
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

    /// Close the microphone array in hardware order via
    /// [`run_hpai_close_sequence`]: stop firmware streaming and cut the mic
    /// rail first, run `release_dma` to close and suspend the ADMAC channel,
    /// power down the LEAP leaves and idle `hpai`, release `cout` last, and
    /// release the privacy indicator once the stop is confirmed.
    pub(super) fn hpai_close<R>(&self, release_dma: impl FnOnce() -> R) -> R {
        run_hpai_close_sequence(
            || {
                self.flush_hpai_start();
                let stopped = self.hpai_stop();
                // As macOS does: the stream's stop, then the rail.
                *self.hpai_supply.lock() = None;
                stopped
            },
            release_dma,
            || self.service_release(&self.hpai, &self.hpai_domains(), &[&self.pd_leap_s]),
            || self.service_put(&self.cout),
            |stopped| self.hpai_gate.release(&self.dev, stopped),
        )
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
        self.service_startup(&self.spkr, &self.spkr_domains(), &[])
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

    fn resume_deferred_leaves(&self) -> Result<()> {
        for pd in [
            &self.pd_mca1,
            &self.pd_mca0,
            &self.pd_tx0,
            &self.pd_leap_mca,
            &self.pd_rx0,
            &self.pd_base_ns,
            &self.pd_leap_ns,
            &self.pd_leap_s,
        ]
        .into_iter()
        .flatten()
        {
            pd.resume_deferred()?;
        }
        if has_legacy_admac_pds(
            self.pd_base_ns.is_some(),
            self.pd_leap_ns.is_some(),
            self.pd_leap_s.is_some(),
        ) {
            for_each_dma_power_domain(&self.dev, |pd_np| {
                #[cfg(CONFIG_APPLE_PMGR_PWRSTATE)]
                {
                    // SAFETY: `pd_np` is a live device-tree node reference held
                    // for the duration of this callback.
                    let rc = unsafe { bindings::apple_pmgr_ps_resume_deferred_node(pd_np) };
                    if rc < 0
                        && rc != EINVAL.to_errno()
                        && rc != ENODEV.to_errno()
                        && rc != EOPNOTSUPP.to_errno()
                    {
                        return Err(Error::from_errno(rc));
                    }
                }
                #[cfg(not(CONFIG_APPLE_PMGR_PWRSTATE))]
                let _ = pd_np;
                Ok(())
            })?;
        }
        Ok(())
    }

    /// After system wake (`dpm_complete`): finish any noirq wake power-on that
    /// `apple-pmgr-pwrstate` deferred for a leaf whose stream stayed open across
    /// sleep. When all audio streams are closed (`fabric_ready == 0`), leave the
    /// audio fabric and every leaf off.
    pub(super) fn sleep_restore(&self) {
        if self.fabric_ready.load(Acquire) == 0 {
            return;
        }
        if let Err(e) = power_up_with_fallback(
            || self.resume_deferred_leaves(),
            || self.with_fabric_raised(|| self.resume_deferred_leaves()),
        ) {
            dev_err!(
                self.dev,
                "unable to restore audio leaf power domains after sleep: {:?}\n",
                e
            );
        }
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
        self.flush_spkr_start();
        if self.spkr.running.load(Relaxed) {
            if let Err(e) = self.spkr_set_mute(true) {
                dev_err!(self.dev, "spkr: mute failed: {:?}\n", e);
            }
        }
        self.service_shutdown(&self.spkr, &self.spkr_domains(), &[]);
    }
}
