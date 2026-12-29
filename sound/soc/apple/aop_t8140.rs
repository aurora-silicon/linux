// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple T8140 (J700, MacBook Neo) AOP audio
//!
//! The AOP firmware owns the audio fabric on this SoC, so the paths the AP
//! sees are its services:
//!
//! * `lpai`, the low-power microphone: 16 kHz stereo S32 frames (24
//!   meaningful bits) produced into a 512 KiB host ring mapped through
//!   dart-aop stream 9, with a cursor report every 3,200 frames.  There is
//!   no DMA engine on the host side: the ring is bound to the firmware over
//!   the AOP setup port (the AOP driver owns it, the firmware binds it once
//!   per boot, and hands out reads of it) and the driver copies each
//!   reported span into the ALSA buffer of the first PCM of its own card.
//! * `hpai`, the high-quality microphone array: a PDM part behind the AOP,
//!   read back as float32 over leap-s ADMAC RX0.  It has no codec and no
//!   serializer of ours, so it is the second PCM of the driver's own card,
//!   as the other AOP microphones are on the machines with an `aop_audio`
//!   node.
//! * `cout`/`cin` (the CS42L83 jack on MCA1, base-ns ADMAC TX2/RX2), `spkr`
//!   (the MAX98360A speakers on LEAP TX0, leap-ns ADMAC TX0) and `tap `
//!   (the speaker tap, base-ns RX1): ASoC back-end DAIs that attach the
//!   service, request its power states (`pw0 ` idle, `pwrd` running, the
//!   firmware then runs the serializer clocks) and runtime-power the
//!   AP-side PMGR leaves, with DPCM front-end PCMs on the ADMAC channels.
//!   The macaudio J700 variant links them to the codecs.
//!
//! The speaker front-end is copy-only: the LEAP consumes float32 and the
//! driver converts each S32 sample through the amplifier's full scale and
//! the "Speaker Playback Volume" control, below one of two ceilings that
//! macaudio selects with the protection interface: half the amplifier's full
//! scale under the volume lock of a protection daemon, the full scale under
//! the lease of a protection engine in the signal path.
//!
//! Closing the lid disconnects both internal microphones in hardware.  The
//! array then reads back as digital silence, but the low-power microphone's
//! decimator, fed a PDM line held low, reads back as a constant close to
//! negative full scale.  While a lid is closed the card's "Internal Mic" jack
//! reads unplugged (`aop_lid`), so userspace stops offering the microphones.
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

mod asoc;
mod mic_pcm;
mod power;
mod protocol;
mod speaker;
#[cfg(CONFIG_KUNIT = "y")]
mod tests;

use core::{
    ffi::c_void,
    ptr, //
};

use crate::aop_capture_gate::CaptureGate;
use crate::aop_lid::MicLid;
use crate::aop_mic as mic;
use kernel::{
    bindings,
    c_str,
    device,
    device::property::FwNode,
    device::Core,
    dma::{
        Device as DmaDevice,
        DmaMask, //
    },
    new_mutex,
    new_spinlock,
    platform,
    prelude::*,
    regulator::{
        self,
        Regulator, //
    },
    soc::apple::aop::{
        EPICService,
        ReportListener,
        SourceRing,
        AOP, //
    },
    str::CString,
    sync::{
        aref::ARef,
        atomic::{
            Atomic,
            AtomicFlag,
            Relaxed, //
        },
        Arc,
        Completion,
        Mutex,
        SpinLock, //
    },
    types::ForeignOwnable,
    workqueue::{
        impl_has_work,
        new_work,
        Work,
        WorkItem, //
    }, //
};

use self::{
    asoc::{AsocContext, DAI_COUNT},
    mic_pcm::{pcm_free_private, StreamState, HPAI_OPS, LPAI_OPS},
    power::{LpaiRun, PowerDomain, Service},
    protocol::{
        AUDIO_DEV_CIN, AUDIO_DEV_COUT, AUDIO_DEV_HPAI, AUDIO_DEV_LPAI, AUDIO_DEV_SPKR,
        AUDIO_DEV_TAP, EPIC_SUBTYPE_PRODUCER_REPORT, HPAI_CHANNELS, HPAI_RATE, LPAI_CHANNELS,
        LPAI_PERIODS_MAX, LPAI_PERIOD_BYTES, LPAI_RATE, POWER_STATE_IDLE, RING_BYTES,
    },
    speaker::SPKR_VOLUME_MAX,
};

unsafe extern "C" {
    fn apple_aop_lpai_indicator_set(dev: *mut c_void, on: bool) -> i32;
    fn apple_aop_hpai_indicator_set(dev: *mut c_void, on: bool) -> i32;
    fn apple_aop_lpai_pcm_owner(dev: *mut c_void, pcm: *mut c_void) -> i32;
    fn apple_aop_hpai_pcm_owner(dev: *mut c_void, pcm: *mut c_void) -> i32;
}

/// Marks a capture PCM of the unregistered card as shown by the kernel's
/// indicator when its microphone's gate is wired (aop-capture-indicator.c).
type PcmOwner = unsafe extern "C" fn(*mut c_void, *mut c_void) -> i32;

#[pin_data]
struct SndSocT8140AopData {
    dev: ARef<device::Device>,
    adata: Arc<dyn AOP>,
    service: EPICService,
    ring: Arc<SourceRing>,
    ring_bytes: Atomic<u32>,
    sequence: Atomic<u32>,
    /// The low-power microphone PCM holds a reference on `lpai_run`.
    powered: AtomicFlag,
    /// A low-power microphone report arrived since the last run request.
    reported: AtomicFlag,
    /// Completed by the first report after a run request, see
    /// [`SndSocT8140AopData::with_fabric_raised`].
    #[pin]
    first_report: Completion,
    /// The low-power microphone stream is triggered (set and cleared under
    /// the ALSA stream lock, read by the report path).
    running: AtomicFlag,
    /// The low-power microphone's hardware pointer.  Stored with release
    /// after the frames before it are in the ALSA buffer, loaded with acquire
    /// by the .pointer callback, which ALSA calls without the stream state's
    /// lock (a status or HWSYNC on another CPU).
    hw_ptr_frames: Atomic<u32>,
    /// One warning per producer-report fault class and driver instance.
    report_warnings: [AtomicFlag; 5],
    /// The back-end services: the jack's output and headset microphone,
    /// the speakers and their tap, and the microphone array.
    #[pin]
    cout: Service,
    #[pin]
    cin: Service,
    #[pin]
    spkr: Service,
    #[pin]
    tap: Service,
    #[pin]
    hpai: Service,
    /// The serializer and ADMAC leaves, runtime-powered around streams:
    /// audio_mca1_m (jack), audio_mca0_m (tap and the LEAP's serializer),
    /// audio_leap_tx0 and audio_leap_mca (speakers), audio_leap_rx0
    /// (microphone array), and optionally the ADMAC leaves audio_base_ns_a,
    /// audio_leap_ns_a, and audio_leap_s_a (absent on older DTBs where the
    /// ADMAC nodes own them directly).
    pd_mca1: Option<PowerDomain>,
    pd_mca0: Option<PowerDomain>,
    pd_tx0: Option<PowerDomain>,
    pd_leap_mca: Option<PowerDomain>,
    pd_rx0: Option<PowerDomain>,
    pd_base_ns: Option<PowerDomain>,
    pd_leap_ns: Option<PowerDomain>,
    pd_leap_s: Option<PowerDomain>,
    /// Active service acquisitions whose audio fabric bring-up has completed:
    /// 0 -> first open raises the fabric via `lpai` upfront to avoid a PMGR
    /// timeout while AOP holds the fabric gated; > 0 -> leaves power up
    /// directly with timeout fallback.
    fabric_ready: Atomic<u32>,
    /// A speaker stream has been triggered and not yet stopped.
    spkr_want_run: AtomicFlag,
    /// A microphone-array stream has been triggered and not yet stopped.
    hpai_want_run: AtomicFlag,
    /// The microphones' admission through the display indicator.
    lpai_gate: CaptureGate,
    hpai_gate: CaptureGate,
    /// The array's rail (ADT function-input_power_enable), held while its
    /// service runs.
    #[pin]
    hpai_supply: Mutex<Option<Regulator<regulator::Enabled>>>,
    /// "Speaker Playback Volume" (REG_SPKR_VOLUME), 0..=SPKR_VOLUME_MAX.
    spkr_volume: Atomic<u32>,
    /// REG_SPKR_FULL_SCALE: the volume is below SPKR_CEILING_Q31, not the
    /// legacy ceiling.
    spkr_full_scale: AtomicFlag,
    /// The sleeping firmware starts queued from the atomic triggers.
    #[pin]
    spkr_start_work: Work<Self, SPKR_START_WORK>,
    #[pin]
    hpai_start_work: Work<Self, HPAI_START_WORK>,
    /// The card's "Internal Mic" jack, unplugged while a lid is closed.
    mic: Arc<MicLid>,
    #[pin]
    stream: SpinLock<StreamState>,
    /// Every lpai power request goes through here, see
    /// [`SndSocT8140AopData::lpai_run_get`].
    #[pin]
    lpai_run: Mutex<LpaiRun>,
}

const SPKR_START_WORK: u64 = 0;
const HPAI_START_WORK: u64 = 1;

impl_has_work! {
    impl HasWork<Self, SPKR_START_WORK> for SndSocT8140AopData { self.spkr_start_work }
    impl HasWork<Self, HPAI_START_WORK> for SndSocT8140AopData { self.hpai_start_work }
}

/// The speaker stream start (pwrd + unmute), queued by the back-end DAI's
/// trigger START: those are sleeping firmware calls, and the DMA must already
/// be running when the LEAP starts consuming.
impl WorkItem<SPKR_START_WORK> for SndSocT8140AopData {
    type Pointer = Arc<Self>;

    fn run(this: Arc<Self>) {
        if let Err(e) = this.spkr_go() {
            dev_err!(this.dev, "spkr: start failed: {:?}\n", e);
        }
    }
}

/// The microphone-array stream start (`pwrd`), queued by its PCM trigger
/// START for the same reason as the speaker's: the ADMAC must already be
/// running before the LEAP starts producing.
impl WorkItem<HPAI_START_WORK> for SndSocT8140AopData {
    type Pointer = Arc<Self>;

    fn run(this: Arc<Self>) {
        if let Err(e) = this.hpai_go() {
            dev_err!(this.dev, "hpai: start failed: {:?}\n", e);
        }
    }
}

/// Copies the NUL-terminated `source` into the fixed-size C string field
/// `target`; EINVAL if it does not fit.
fn copy_str(target: &mut [u8], source: &[u8]) -> Result {
    target
        .get_mut(..source.len())
        .ok_or(EINVAL)?
        .copy_from_slice(source);
    Ok(())
}

pub(crate) struct SndSocT8140AopDriver {
    card: *mut bindings::snd_card,
    /// The card's two microphone PCMs, null until created.
    pcms: [*mut bindings::snd_pcm; 2],
    data: Arc<SndSocT8140AopData>,
    asoc: KBox<AsocContext>,
    asoc_registered: bool,
    closed: AtomicFlag,
}

// SAFETY: the raw card pointer is only used from probe, unbind and drop,
// which the driver core serializes; the card's own state is guarded by
// ALSA.  Everything else is `Send + Sync` on its own.
unsafe impl Send for SndSocT8140AopDriver {}
// SAFETY: as for `Send`.
unsafe impl Sync for SndSocT8140AopDriver {}

impl SndSocT8140AopDriver {
    fn new(data: Arc<SndSocT8140AopData>, fwnode: &FwNode) -> Result<Self> {
        // From here on a failure drops `this`, whose teardown undoes
        // whatever was set up.
        let mut this = SndSocT8140AopDriver {
            card: ptr::null_mut(),
            pcms: [ptr::null_mut(); 2],
            asoc: AsocContext::new(data.clone())?,
            data: data.clone(),
            asoc_registered: false,
            closed: AtomicFlag::new(false),
        };

        // The low-power microphone: its ring is reported to us by the
        // firmware for the AOP's lifetime.
        data.attach_device(AUDIO_DEV_LPAI, "lpai")?;
        data.set_channel_control()?;
        data.read_geometry()?;
        let listener: Arc<dyn ReportListener> = data.clone();
        data.adata
            .add_report_listener(data.service, EPIC_SUBTYPE_PRODUCER_REPORT, listener)?;

        // SAFETY: FFI call with the live device and the module; `this.card` receives the new card.
        let ret = unsafe {
            bindings::snd_card_new(
                data.dev.as_raw(),
                -1,
                ptr::null(),
                kernel::module::this_module::<crate::LocalModule>().as_ptr(),
                0,
                &mut this.card,
            )
        };
        if ret < 0 {
            dev_err!(data.dev, "unable to allocate the sound card\n");
            return Err(Error::from_errno(ret));
        }
        // The built-in microphone card: the same names on every Mac.
        let chassis = fwnode
            .property_read::<CString>(c_str!("apple,chassis-name"))
            .required_by(&data.dev)?;
        let machine_kind = fwnode
            .property_read::<CString>(c_str!("apple,machine-kind"))
            .required_by(&data.dev)?;
        let names = mic::CardNames::new(&machine_kind, &chassis)?;
        // SAFETY: `card` was created by `snd_card_new` above and is not
        // registered yet, so nothing else accesses it.
        let card = unsafe { &mut *this.card };
        let named = copy_str(&mut card.driver, mic::CARD_DRIVER.to_bytes_with_nul())
            .and_then(|()| copy_str(&mut card.id, names.id.to_bytes_with_nul()))
            .and_then(|()| copy_str(&mut card.shortname, names.name.to_bytes_with_nul()))
            .and_then(|()| copy_str(&mut card.longname, names.name.to_bytes_with_nul()));
        if let Err(e) = named {
            dev_err!(
                data.dev,
                "apple,chassis-name or apple,machine-kind too long for the card names\n"
            );
            return Err(e);
        }

        this.new_pcm(
            mic::HQAI_DEVICE,
            mic::HQAI_PCM_ID,
            mic::HQAI_PCM_NAME,
            &HPAI_OPS,
            HPAI_CHANNELS,
            HPAI_RATE,
            apple_aop_hpai_pcm_owner,
        )?;
        this.new_pcm(
            mic::LPMIC_DEVICE,
            mic::LPMIC_PCM_ID,
            mic::LPMIC_PCM_NAME,
            &LPAI_OPS,
            LPAI_CHANNELS,
            LPAI_RATE,
            apple_aop_lpai_pcm_owner,
        )?;

        // Both microphones' jack: unplugged while a lid is closed.
        data.mic.attach(&data.dev, this.card)?;

        // SAFETY: `card` was created by `snd_card_new` above and is not registered yet.
        let ret = unsafe { bindings::snd_card_register(this.card) };
        if ret < 0 {
            dev_err!(data.dev, "unable to register the sound card\n");
            return Err(Error::from_errno(ret));
        }

        // The ASoC side: the jack (cout) and speaker back-ends, the
        // front-end PCMs and the speaker volume control.
        // SAFETY: the descriptor, the DAI table and the controls are heap
        // allocations owned by `this.asoc`, which outlives the component.
        let ret = unsafe {
            bindings::snd_soc_register_component(
                data.dev.as_raw(),
                &this.asoc.component,
                this.asoc.dais.get().cast(),
                DAI_COUNT as i32,
            )
        };
        if ret < 0 {
            dev_err!(data.dev, "unable to register the ASoC component: {}\n", ret);
            return Err(Error::from_errno(ret));
        }
        this.asoc_registered = true;
        Ok(this)
    }

    /// One capture PCM of the card, with the driver data as its private
    /// data.
    #[allow(clippy::too_many_arguments)]
    fn new_pcm(
        &mut self,
        device: i32,
        id: &'static core::ffi::CStr,
        name: &'static core::ffi::CStr,
        ops: &'static bindings::snd_pcm_ops,
        channels: u32,
        rate: u32,
        owner: PcmOwner,
    ) -> Result<()> {
        let mut pcm = ptr::null_mut();
        // SAFETY: `card` was created by `snd_card_new`; `pcm` receives the new PCM.
        let ret =
            unsafe { bindings::snd_pcm_new(self.card, id.as_char_ptr(), device, 0, 1, &mut pcm) };
        if ret < 0 {
            dev_err!(self.data.dev, "unable to allocate PCM {}\n", device);
            return Err(Error::from_errno(ret));
        }
        // SAFETY: the card is not registered yet and `pcm` is live.
        let ret = unsafe { owner(self.data.dev.as_raw().cast(), pcm.cast()) };
        if ret < 0 {
            dev_warn!(
                self.data.dev,
                "PCM {}: indicator ownership not advertised: {}\n",
                device,
                ret
            );
        }
        // SAFETY: `pcm` was created by `snd_pcm_new` above; the ops are static and the private
        // data is an `Arc` released by `pcm_free_private`.
        unsafe {
            bindings::snd_pcm_set_ops(pcm, bindings::SNDRV_PCM_STREAM_CAPTURE as i32, ops);
            (*pcm).private_data = self.data.clone().into_foreign().cast();
            (*pcm).private_free = Some(pcm_free_private);
            (*pcm).info_flags = 0;
        }
        self.pcms[device as usize] = pcm;
        // SAFETY: as above.
        copy_str(unsafe { &mut (*pcm).name }, name.to_bytes_with_nul())?;
        if device == mic::LPMIC_DEVICE {
            // The low-power microphone's buffer is filled by the driver from
            // the source ring; the array's is set up on its DMA device at
            // open.
            // SAFETY: `pcm` is live; a vmalloc buffer needs no device.
            unsafe {
                bindings::snd_pcm_set_managed_buffer_all(
                    pcm,
                    bindings::SNDRV_DMA_TYPE_VMALLOC as i32,
                    ptr::null_mut(),
                    LPAI_PERIOD_BYTES * 4,
                    LPAI_PERIOD_BYTES * LPAI_PERIODS_MAX as usize,
                );
            }
        }
        // SAFETY: `card` is live and not registered yet.
        unsafe { mic::add_component(self.card, device, channels, rate) }
    }

    /// Before any device suspends: stop the card's microphone PCMs and release
    /// their display indicators ahead of async display suspend. Userspace
    /// prepares its streams again afterwards, since none of them can resume.
    pub(crate) fn sleep_stop_mics(&self) {
        for pcm in self.pcms.iter().copied().filter(|pcm| !pcm.is_null()) {
            // SAFETY: the PCMs live as long as the card, and the driver core keeps
            // unbind away from a system sleep.
            let ret = unsafe { bindings::snd_pcm_suspend_all(pcm) };
            if ret < 0 {
                dev_err!(self.data.dev, "unable to suspend a PCM: {}\n", ret);
            }
        }
        self.data.sleep_stop_mics();
    }

    /// During device suspend: stop whatever the firmware runs for the sound
    /// card's speaker and jack back-end streams.
    pub(crate) fn sleep_stop_streams(&self) {
        self.data.sleep_stop_streams();
    }

    /// After system wake: restore any sleep-driver-owned leaf power domains
    /// whose stream remained open across sleep.
    pub(crate) fn sleep_restore(&self) {
        self.data.sleep_restore();
    }

    /// Undo probe: stop the reports, unregister the ASoC component and free
    /// the card (which closes every stream, releasing its channel and power
    /// references), then return lpai to idle.  Runs from unbind, and again
    /// (as a no-op) from Drop; also on a failed probe, with whatever had
    /// been set up.
    fn teardown(&self) {
        if self.closed.xchg(true, Relaxed) {
            return;
        }
        self.data.running.store(false, Relaxed);
        // The last jack report finishes before the card, and the jack with
        // it, goes away.
        self.data.mic.detach();
        // Stop reports before ALSA destroys any substream or module callback.
        self.data
            .adata
            .remove_report_listener(&self.data.service, EPIC_SUBTYPE_PRODUCER_REPORT);
        if self.asoc_registered {
            // SAFETY: the context remains owned until after unregister
            // completes PCM, DAI and control callbacks.
            unsafe {
                bindings::snd_soc_unregister_component_by_driver(
                    self.data.dev.as_raw(),
                    &self.asoc.component,
                )
            };
        }
        self.data.flush_spkr_start();
        self.data.flush_hpai_start();
        if !self.card.is_null() {
            // SAFETY: the card is freed once, while the binding remains live.
            unsafe { bindings::snd_card_free(self.card) };
        }
        // Every stream is closed now; retry an idle request that failed then.
        let mut run = self.data.lpai_run.lock();
        if run.running && self.data.set_power(POWER_STATE_IDLE).is_ok() {
            run.running = false;
        }
    }
}

impl Drop for SndSocT8140AopDriver {
    fn drop(&mut self) {
        self.teardown();
    }
}

/// The T8140 backend of the AOP audio driver, selected by its compatible.
impl SndSocT8140AopDriver {
    pub(crate) fn probe(pdev: &platform::Device<Core<'_>>) -> Result<Self> {
        let dev = ARef::<device::Device>::from(pdev.as_ref());
        // SAFETY: this is a service device the AOP core registered, being
        // probed here; the lookup defers the probe until the core has
        // published its driver data.
        let adata = unsafe { <dyn AOP>::from_child(pdev.as_ref()) }?;
        // SAFETY: the AOP core sets this child's platform data to the EPIC
        // service it created the child for; it lives as long as the child.
        let service = unsafe { (*dev.as_raw()).platform_data as *const EPICService };
        if service.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: the pointer was checked above and stays valid with the child.
        let svc = unsafe { *service };

        // A capture takes the array's rail, which needs the SMC's GPIOs bound.
        Regulator::<regulator::Disabled>::get(&dev, c"mic")?;

        // The source ring: 512 KiB through our own IOMMU stream (dart-aop 9),
        // owned by the AOP driver because the firmware binds it once per boot.
        // SAFETY: no DMA is in flight on this device yet.
        unsafe { pdev.dma_set_mask_and_coherent(DmaMask::new::<42>())? };
        let ring = adata.source_ring(pdev.as_ref(), RING_BYTES)?;

        // The serializer and ADMAC leaves.  A missing serializer leaf only
        // disables the paths that need it (failing to open with ENODEV); the
        // ADMAC leaves are optional for older DTBs where the ADMAC nodes hold
        // them directly.  All attached leaves sit behind AOP-owned audio
        // fabric domains that stay off while idle, so mark them
        // sleep-driver-owned even on DTBs that predate the property.
        let mut pds: [Option<PowerDomain>; 8] = [None, None, None, None, None, None, None, None];
        for (slot, (name, dt_name, optional)) in pds.iter_mut().zip([
            ("mca1", c"mca1", false),
            ("mca0", c"mca0", false),
            ("tx0", c"tx0", false),
            ("leap mca", c"mca", false),
            ("rx0", c"rx0", false),
            ("base-ns", c"base-ns", true),
            ("leap-ns", c"leap-ns", true),
            ("leap-s", c"leap-s", true),
        ]) {
            match PowerDomain::attach(&dev, name, dt_name) {
                Ok(Some(pd)) => {
                    pd.set_sleep_driver_owned();
                    *slot = Some(pd);
                }
                Ok(None) if optional => {}
                Ok(None) => dev_warn!(dev, "no {} power domain\n", name),
                Err(e) => dev_warn!(dev, "{} power domain attach failed: {:?}\n", name, e),
            }
        }
        let [pd_mca1, pd_mca0, pd_tx0, pd_leap_mca, pd_rx0, pd_base_ns, pd_leap_ns, pd_leap_s] =
            pds;
        if power::has_legacy_admac_pds(
            pd_base_ns.is_some(),
            pd_leap_ns.is_some(),
            pd_leap_s.is_some(),
        ) {
            power::mark_legacy_admac_sleep_driver_owned(&dev)?;
        }

        let fwnode = pdev.as_ref().fwnode().ok_or(ENOENT)?;
        let mic = MicLid::new()?;
        let data = Arc::pin_init(
            pin_init!(SndSocT8140AopData {
                dev,
                adata,
                service: svc,
                ring,
                ring_bytes: Atomic::new(0),
                sequence: Atomic::new(0),
                powered: AtomicFlag::new(false),
                reported: AtomicFlag::new(false),
                first_report <- Completion::new(),
                running: AtomicFlag::new(false),
                hw_ptr_frames: Atomic::new(0),
                report_warnings: [const { AtomicFlag::new(false) }; 5],
                cout <- Service::new(AUDIO_DEV_COUT, "cout"),
                cin <- Service::new(AUDIO_DEV_CIN, "cin"),
                spkr <- Service::new(AUDIO_DEV_SPKR, "spkr"),
                tap <- Service::new(AUDIO_DEV_TAP, "tap"),
                hpai <- Service::new(AUDIO_DEV_HPAI, "hpai"),
                pd_mca1,
                pd_mca0,
                pd_tx0,
                pd_leap_mca,
                pd_rx0,
                pd_base_ns,
                pd_leap_ns,
                pd_leap_s,
                fabric_ready: Atomic::new(0),
                spkr_want_run: AtomicFlag::new(false),
                hpai_want_run: AtomicFlag::new(false),
                lpai_gate: CaptureGate::new("lpai", apple_aop_lpai_indicator_set),
                hpai_gate: CaptureGate::new("hpai", apple_aop_hpai_indicator_set),
                hpai_supply <- new_mutex!(None),
                spkr_volume: Atomic::new(SPKR_VOLUME_MAX),
                spkr_full_scale: AtomicFlag::new(false),
                spkr_start_work <- new_work!("SndSocT8140AopData::spkr_start_work"),
                hpai_start_work <- new_work!("SndSocT8140AopData::hpai_start_work"),
                mic,
                stream <- new_spinlock!(StreamState {
                    substream: ptr::null_mut(),
                    copied: None,
                    hw_ptr_bytes: 0,
                    period_acc: 0,
                    buffer_bytes: 0,
                }),
                lpai_run <- new_mutex!(LpaiRun {
                    users: 0,
                    running: false,
                }),
            }),
            GFP_KERNEL,
        )?;
        Self::new(data, fwnode)
    }

    pub(crate) fn unbind(&self) {
        self.teardown();
    }
}
