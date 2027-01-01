// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! The AOP's voice trigger: a wake-word detector that runs on the always-on processor.
//!
//! The firmware announces it as the `aop-voicetrigger` service. Given a detection model, it
//! listens on the low-power microphone input and reports each detection; the host gets no audio,
//! only the report. This driver exposes it as `/dev/aop-voicetrigger`:
//!
//! - a write() of a whole model starts listening with it, and replaces the model if it already
//!   listens;
//! - read() returns one [`Event`] per detection, blocking until there is one;
//! - closing the last file stops listening.
//!
//! One process opens it at a time. While it listens, the device is a wake source: with its
//! `power/wakeup` enabled (the default), each detection is a wakeup event and the AOP keeps
//! listening through suspend-to-idle. See Documentation/ABI/testing/dev-aop-voicetrigger.
//!
//! The protocol, as the firmware speaks it on J414s (T6020) and as the host side of macOS 13.5
//! drives it (traced under the hypervisor):
//!
//! - The engine's state is a FourCC, read as property [`PROP_STATE`]: [`STATE_READY`] (no model),
//!   [`STATE_CONFIGURED`] and [`STATE_RUNNING`]. No report announces a change, so the host reads
//!   it until the state it waits for.
//! - [`SUBTYPE_CONFIGURE`], an EPIC command, hands the engine the model in a buffer it reads by
//!   address ([`ConfigureArgs`]); [`SUBTYPE_START`] starts it, [`SUBTYPE_RESET`] stops it and
//!   leaves it configured.
//! - The engine hears nothing until the audio service powers its input, the device
//!   [`AUDIO_DEV_VT_INPUT`] (distinct from the `'lpai'` capture PCM), as macOS does right after
//!   the start.
//! - Each detection sends a [`SUBTYPE_TRIGGER`] report ([`TriggerReport`]). The firmware sends a
//!   second report for a detection, with the same start sample, when the next one begins; only
//!   the first becomes an event.

use core::mem::{offset_of, size_of};
use kernel::{
    bindings, c_str,
    device::{Core, Device},
    dma::Coherent,
    error::to_result,
    fs::{file::flags::O_NONBLOCK, File, Kiocb},
    iov::{IovIterDest, IovIterSource},
    miscdevice::{MiscDevice, MiscDeviceOptions, MiscDeviceRegistration},
    module_platform_driver, new_mutex, new_poll_condvar, new_spinlock, new_work, platform,
    prelude::*,
    soc::apple::aop::{from_fourcc, EPICService, ReportListener, AOP},
    sync::{
        aref::ARef,
        atomic::{Acquire, Atomic, Relaxed, Release},
        poll::{PollCondVar, PollTable},
        Arc, Mutex, SpinLock,
    },
    time::{delay::fsleep, Delta, Instant, Monotonic},
    transmute::AsBytes,
    types::ForeignOwnable,
    workqueue::{OwnedQueue, Work, WorkItem},
};

unsafe extern "C" {
    fn apple_aop_vt_privacy_init(
        dev: *mut c_void,
        revoke_cb: Option<unsafe extern "C" fn(*mut c_void)>,
        cb_data: *mut c_void,
    ) -> *mut c_void;
    fn apple_aop_vt_privacy_shutdown(p: *mut c_void);
    fn apple_aop_vt_privacy_exit(p: *mut c_void);
    fn apple_aop_vt_privacy_acquire(p: *mut c_void) -> i32;
    fn apple_aop_vt_privacy_release(p: *mut c_void);
}

struct VtPrivacy {
    ctx: Atomic<usize>,
    cb_arc: Atomic<usize>,
}

impl VtPrivacy {
    fn new() -> Self {
        Self {
            ctx: Atomic::new(0),
            cb_arc: Atomic::new(0),
        }
    }

    fn init(
        &self,
        dev: &Device,
        vt: &Arc<VoiceTrigger>,
        revoke_cb: unsafe extern "C" fn(*mut c_void),
    ) -> Result {
        let cb_data = vt.clone().into_foreign();
        // SAFETY: `dev` is valid and `cb_data` is an `Arc::into_foreign` pointer kept alive until
        // `VtPrivacy::shutdown` reclaims it after releasing any `capture_privacy` handle.
        let p = unsafe {
            apple_aop_vt_privacy_init(dev.as_raw().cast(), Some(revoke_cb), cb_data)
        };
        if p.is_null() {
            // SAFETY: `cb_data` was just produced by `Arc::into_foreign` and was not stored.
            unsafe { drop(Arc::<VoiceTrigger>::from_foreign(cb_data)) };
            return Err(ENOMEM);
        }
        self.cb_arc.store(cb_data as usize, Release);
        self.ctx.store(p as usize, Release);
        Ok(())
    }

    fn acquire(&self) -> Result {
        let p = self.ctx.load(Acquire) as *mut c_void;
        if p.is_null() {
            return Err(EAGAIN);
        }
        // SAFETY: `p` is valid until `Drop`.
        to_result(unsafe { apple_aop_vt_privacy_acquire(p) })
    }

    fn release(&self) {
        let p = self.ctx.load(Acquire) as *mut c_void;
        if !p.is_null() {
            // SAFETY: `p` is valid until `Drop`.
            unsafe { apple_aop_vt_privacy_release(p) };
        }
    }

    fn shutdown(&self) {
        let p = self.ctx.load(Acquire) as *mut c_void;
        if !p.is_null() {
            // SAFETY: `p` is valid until `Drop`.
            unsafe { apple_aop_vt_privacy_shutdown(p) };
        }
        let cb_data = self.cb_arc.xchg(0, Acquire) as *mut c_void;
        if !cb_data.is_null() {
            // SAFETY: `cb_data` was produced by `Arc::into_foreign`, and `shutdown()` above
            // released any `capture_privacy` handle so `revoke_cb` can no longer be called.
            unsafe { drop(Arc::<VoiceTrigger>::from_foreign(cb_data)) };
        }
    }
}

impl Drop for VtPrivacy {
    fn drop(&mut self) {
        self.shutdown();
        let p = self.ctx.load(Acquire) as *mut c_void;
        if !p.is_null() {
            // SAFETY: `p` was returned by `apple_aop_vt_privacy_init`.
            unsafe { apple_aop_vt_privacy_exit(p) };
        }
    }
}

/// # Safety
///
/// Called from the capture privacy core with `cb_data = Arc::into_foreign(vt)`.
unsafe extern "C" fn vt_privacy_revoke_cb(cb_data: *mut c_void) {
    // SAFETY: `cb_data` is `Arc::into_foreign(vt)`, kept alive until `VtPrivacy::shutdown()`
    // releases any `capture_privacy` handle before reclaiming the `Arc`.
    let vt = unsafe { Arc::<VoiceTrigger>::borrow(cb_data) };
    vt.revoked.store(true, Release);
    let _ = vt.workqueue.enqueue(Arc::from(vt));
}

/// EPIC call: reads a property of the service; its argument is `{0, property}`.
const SUBTYPE_GET_PROPERTY: u16 = 0xa;
/// The engine's state, a FourCC.
const PROP_STATE: u32 = 1;
const STATE_CONFIGURED: u32 = from_fourcc(b"cnfg");
const STATE_RUNNING: u32 = from_fourcc(b"runn");
/// The state before the first configure.
const STATE_READY: u32 = from_fourcc(b"redy");

/// EPIC command: hands the engine a model ([`ConfigureArgs`]).
const SUBTYPE_CONFIGURE: u16 = 0x22;
/// EPIC call: starts the configured engine.
const SUBTYPE_START: u16 = 0x23;
/// EPIC call: stops the engine; it stays configured.
const SUBTYPE_RESET: u16 = 0x24;
/// Room for the replies to configure, start and reset (the start's is 228 bytes on T6020).
const REPLY_LEN: usize = 256;
/// The report of a detection.
const SUBTYPE_TRIGGER: u16 = 0xc5;

/// The buffer the engine is configured with. The engine builds its state in the same buffer:
/// with only the model's bytes it refuses the model (`kIOReturnNoResources`). macOS hands it
/// this size.
const MODEL_BUFFER_SIZE: usize = 0xa000;

/// How long the engine takes to reach a state, at most; it takes under 100 ms on T6020.
const STATE_WAIT_MS: i64 = 2000;
const STATE_POLL_MS: i64 = 20;

/// The audio service's wrapped call (EPIC subtype), and its call type that sets a device property.
const AUDIO_SUBTYPE_WRAPPED_CALL: u16 = 0x20;
const AUDIO_CALLTYPE_SET_PROP: u32 = 0xc300_0005;
/// The audio service's device that is the voice trigger's input.
const AUDIO_DEV_VT_INPUT: u32 = from_fourcc(b"lai ");
/// The device property that sets its power state.
const AUDIO_PROP_POWER_STATE: u32 = 202;
const AUDIO_POWER_RUNNING: u32 = from_fourcc(b"runn");
const AUDIO_POWER_OFF: u32 = from_fourcc(b"idle");

/// A detection is reported when the engine has heard the phrase out; a report about a detection
/// older than this is the late second report of one (see the module documentation).
const NEW_TRIGGER_MAX_AGE_SAMPLES: u64 = 2 * 16000;

/// Detections kept for read(); the oldest goes first when it fills.
const EVENT_QUEUE_LEN: usize = 16;

/// The arguments of [`SUBTYPE_CONFIGURE`]: the transfer the engine makes. It reads the model at
/// `tx_addr`; nothing goes the other way.
#[repr(C, packed)]
#[derive(Default)]
struct ConfigureArgs {
    retcode: u32,
    rx_addr: u64,
    tx_addr: u64,
    rx_len: u32,
    tx_len: u32,
}

// SAFETY: plain integers, no padding (packed).
unsafe impl AsBytes for ConfigureArgs {}

/// The command header announces the arguments after `retcode`.
const CONFIGURE_INLINE_LEN: u32 = (size_of::<ConfigureArgs>() - size_of::<u32>()) as u32;

/// The audio service's request that sets [`AUDIO_PROP_POWER_STATE`] of [`AUDIO_DEV_VT_INPUT`]. The
/// layout is the audio service's set-property call with its power request (as in the `aop_lpai`
/// driver): the device, a request sequence, the request time in the AOP's 24 MHz timebase, the
/// target state and the parameter (1 for an input).
#[repr(C, packed)]
#[derive(Default)]
struct InputPowerRequest {
    _zero0: u32,
    target: u32,
    calltype: u32,
    _zero1: [u32; 5],
    len: u32,
    _zero2: u32,
    dev_id: u32,
    prop: u32,
    len2: u32,
    // The power setting.
    set_dev_id: u32,
    sequence: u32,
    timestamp: u64,
    _zero3: u32,
    state: u32,
    param: u32,
    _zero4: [u32; 5],
}

// SAFETY: plain integers, no padding (packed).
unsafe impl AsBytes for InputPowerRequest {}

/// The power setting's length, from `set_dev_id` on.
const POWER_SETTING_LEN: u32 =
    (size_of::<InputPowerRequest>() - offset_of!(InputPowerRequest, set_dev_id)) as u32;
/// The call's length as the audio service counts it: the setting and the 48 bytes before it from
/// `len` on.
const POWER_CALL_LEN: u32 = POWER_SETTING_LEN + 0x30;

impl InputPowerRequest {
    fn new(state: u32, sequence: u32) -> Self {
        Self {
            target: u32::MAX,
            calltype: AUDIO_CALLTYPE_SET_PROP,
            len: POWER_CALL_LEN,
            dev_id: AUDIO_DEV_VT_INPUT,
            prop: AUDIO_PROP_POWER_STATE,
            len2: POWER_SETTING_LEN,
            set_dev_id: AUDIO_DEV_VT_INPUT,
            sequence,
            timestamp: aop_timestamp(),
            state,
            param: POWER_PARAM_INPUT,
            ..Default::default()
        }
    }
}

/// The power request's parameter for an input device.
const POWER_PARAM_INPUT: u32 = 1;
/// The AOP's timebase.
const AOP_TIMEBASE_HZ: u64 = 24_000_000;

/// Now, in the AOP's timebase.
fn aop_timestamp() -> u64 {
    // SAFETY: both helpers read the architected timer and take no arguments.
    let (counter, rate) = unsafe {
        (
            bindings::arch_timer_counter(),
            u64::from(bindings::arch_timer_rate()),
        )
    };
    if rate == 0 {
        return 0;
    }
    // In two parts, so that nothing overflows: the rate fits in 32 bits.
    let seconds = counter / rate;
    let remainder = (counter % rate) * AOP_TIMEBASE_HZ / rate;
    seconds
        .wrapping_mul(AOP_TIMEBASE_HZ)
        .wrapping_add(remainder)
}

/// Whether a request that failed with `e` may still have reached the firmware: EAGAIN (the AOP
/// is sleeping) and ENOMEM come before the request is in the AOP's ring, any other may come after.
fn may_have_reached(e: Error) -> bool {
    e != EAGAIN && e != ENOMEM
}

/// States in which the voice trigger engine is confirmed not running.
fn is_stopped_state(state: u32) -> bool {
    state == STATE_CONFIGURED || state == STATE_READY
}

/// Drives the reset step of `stop()` and `rearm_steps()` using injectable
/// callbacks so unit tests exercise the exact production reset-confirmation
/// transitions.
///
/// When `SUBTYPE_RESET` succeeds, wait for a stopped state (`STATE_CONFIGURED`
/// or `STATE_READY`). When firmware refuses `SUBTYPE_RESET` (for instance on an
/// engine that never took a model and is still in `STATE_READY`), read the
/// engine state and accept a stopped state before failing. Transport errors on
/// `SUBTYPE_RESET` propagate immediately without trusting a state read.
fn confirm_reset_with(
    send_reset: impl FnOnce() -> Result<u32>,
    wait_stopped: impl FnOnce() -> Result,
    read_state: impl FnOnce() -> Result<u32>,
    on_refused: impl FnOnce(u32),
) -> Result {
    match send_reset()? {
        0 => wait_stopped(),
        retcode => {
            if let Ok(state) = read_state() {
                if is_stopped_state(state) {
                    return Ok(());
                }
            }
            on_refused(retcode);
            Err(EIO)
        }
    }
}

/// The fields of a [`SUBTYPE_TRIGGER`] report this driver reads (little endian).
struct TriggerReport;

impl TriggerReport {
    /// The trigger time, in microseconds of the AOP's clock (u64).
    const TIME_US: usize = 0;
    /// The first sample of the phrase, in the engine's 16 kHz input count (u64).
    const START_SAMPLE: usize = 8;
    /// Samples since the trigger (u64).
    const AGE_SAMPLES: usize = 16;
    /// The engine's score, an IEEE 754 single.
    const SCORE: usize = 40;
    const LEN: usize = 44;
}

fn le_u32(data: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([data[off], data[off + 1], data[off + 2], data[off + 3]])
}

fn le_u64(data: &[u8], off: usize) -> u64 {
    u64::from(le_u32(data, off)) | (u64::from(le_u32(data, off + 4)) << 32)
}

/// One detection, as read() returns it (little endian, 32 bytes).
#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Event {
    /// CLOCK_BOOTTIME, in nanoseconds, when the report arrived.
    boottime_ns: u64,
    /// The trigger time on the AOP's clock, in microseconds.
    aop_time_us: u64,
    /// The first sample of the phrase, in the engine's 16 kHz input count.
    start_sample: u64,
    /// The engine's score, the bits of an IEEE 754 single.
    score: u32,
    /// Zero.
    reserved: u32,
}

// SAFETY: plain integers, no padding.
unsafe impl AsBytes for Event {}

const _: () = assert!(size_of::<Event>() == 32);

struct EventQueue {
    events: [Event; EVENT_QUEUE_LEN],
    head: usize,
    len: usize,
    /// The start sample of the last detection queued.
    last_start: Option<u64>,
    /// The device is unbound: readers stop waiting.
    gone: bool,
    /// Setting the engine up again after a resume failed: nothing listens. Reported once, by
    /// read() (EIO) and poll() (POLLERR); a new model clears it.
    failed: bool,
    /// Capture privacy revoked the indicator: nothing listens. Reported once, by read() (EPIPE)
    /// and poll() (POLLERR); a new model clears it.
    revoked: bool,
}

impl EventQueue {
    fn push(&mut self, ev: Event) {
        if self.len == EVENT_QUEUE_LEN {
            self.head = (self.head + 1) % EVENT_QUEUE_LEN;
            self.len -= 1;
        }
        self.events[(self.head + self.len) % EVENT_QUEUE_LEN] = ev;
        self.len += 1;
    }

    /// Puts `ev` back in front, as the next to read; a full queue drops it, as if it were the
    /// oldest.
    fn push_front(&mut self, ev: Event) {
        if self.len == EVENT_QUEUE_LEN {
            return;
        }
        self.head = (self.head + EVENT_QUEUE_LEN - 1) % EVENT_QUEUE_LEN;
        self.events[self.head] = ev;
        self.len += 1;
    }

    fn pop(&mut self) -> Option<Event> {
        if self.len == 0 {
            return None;
        }
        let ev = self.events[self.head];
        self.head = (self.head + 1) % EVENT_QUEUE_LEN;
        self.len -= 1;
        Some(ev)
    }
}

/// Core stop/reset state of the voice trigger engine, parameterized by model
/// buffer type `M` so unit tests can exercise the production transitions
/// without DMA allocations.
struct EngineState<M> {
    /// The buffer the engine was configured with. It stays until the engine is reset, or for
    /// good when a reset fails: the firmware may still read it.
    model: Option<M>,
    listening: bool,
    /// The engine's input was asked to power on, and not since to power off.
    input_on: bool,
    /// A firmware stop/reset has not yet been confirmed (after a failed reset or a configure
    /// command that may have reached the firmware).
    reset_pending: bool,
    /// The device unbound; nothing starts any more.
    gone: bool,
}

impl<M> EngineState<M> {
    fn new() -> Self {
        Self {
            model: None,
            listening: false,
            input_on: false,
            reset_pending: false,
            gone: false,
        }
    }

    /// Whether a previous stop left either the engine reset or input power-off unconfirmed.
    fn stop_unconfirmed(&self) -> bool {
        self.reset_pending || (!self.listening && self.input_on)
    }

    /// Whether capture privacy revocation still needs to drive a stop attempt.
    fn needs_revoke_stop(&self) -> bool {
        !self.gone && (self.listening || self.reset_pending || self.input_on)
    }

    fn on_configure_error(&mut self, buf: M, err: Error, leak_model: impl FnOnce(M)) {
        if may_have_reached(err) {
            leak_model(buf);
            self.reset_pending = true;
        }
    }

    fn on_rearm_configure_error(&mut self, err: Error, leak_model: impl FnOnce(M)) {
        if may_have_reached(err) {
            if let Some(buf) = self.model.take() {
                leak_model(buf);
            }
            self.reset_pending = true;
        }
    }

    fn stop_with(
        &mut self,
        clear_wake: impl FnOnce(),
        power_off: impl FnOnce() -> Result,
        reset_engine: impl FnOnce() -> Result,
        release_privacy: impl FnOnce(),
        leak_model: impl FnOnce(M),
    ) {
        // Unbinding stopped it last: past that the AOP may be gone.
        if self.gone {
            return;
        }
        let needs_reset = self.listening || self.model.is_some() || self.reset_pending;
        if !needs_reset && !self.input_on {
            release_privacy();
            return;
        }
        self.listening = false;
        clear_wake();
        if self.input_on && power_off().is_ok() {
            self.input_on = false;
        }
        if needs_reset {
            match reset_engine() {
                Ok(()) => {
                    self.reset_pending = false;
                    drop(self.model.take());
                }
                Err(_) => {
                    self.reset_pending = true;
                    if let Some(buf) = self.model.take() {
                        leak_model(buf);
                    }
                }
            }
        }
        if !self.input_on && !self.reset_pending {
            release_privacy();
        }
    }
}

/// What the engine holds while it listens.
type Engine = EngineState<Coherent<'static, [u8]>>;

/// The shared state of the device, its open file and its report listener.
#[pin_data]
struct VoiceTrigger {
    dev: ARef<Device>,
    aop: Arc<dyn AOP>,
    service: EPICService,
    #[pin]
    engine: Mutex<Engine>,
    #[pin]
    queue: SpinLock<EventQueue>,
    #[pin]
    queue_cv: PollCondVar,
    /// A file is open.
    open: Atomic<bool>,
    /// The last power request's sequence number.
    power_sequence: Atomic<u32>,
    /// A resume asked for the engine to be set up again; a new model clears it.
    rearm_needed: Atomic<bool>,
    /// Capture privacy revoked the indicator; cleared by `workqueue` or a new model.
    revoked: Atomic<bool>,
    privacy: VtPrivacy,
    /// Ordered workqueue for resume re-arm and capture privacy revoke work.
    workqueue: OwnedQueue,
    /// Sets the engine up again after a system resume, or stops it on privacy revoke.
    #[pin]
    resume_work: Work<VoiceTrigger>,
}

kernel::impl_has_work! {
    impl HasWork<VoiceTrigger> for VoiceTrigger { self.resume_work }
}

impl WorkItem for VoiceTrigger {
    type Pointer = Arc<VoiceTrigger>;

    fn run(vt: Arc<Self>) {
        let mut eng = vt.engine.lock();
        if vt.revoked.xchg(false, Acquire) {
            vt.rearm_needed.store(false, Relaxed);
            if eng.needs_revoke_stop() {
                let was_listening = eng.listening;
                dev_info!(vt.dev, "capture privacy revoked: stopping\n");
                vt.stop(&mut eng);
                if was_listening {
                    vt.notify_revoked();
                }
            }
            return;
        }
        if !vt.rearm_needed.xchg(false, Relaxed) || eng.gone || !eng.listening {
            return;
        }
        // Suspend drains this work before the AOP sleeps, so no sleep begins while it runs.
        match vt.rearm(&mut eng) {
            Ok(()) => dev_dbg!(vt.dev, "listening again after a resume\n"),
            Err(e) => {
                dev_err!(vt.dev, "not listening after a resume: {:?}\n", e);
                vt.queue.lock().failed = true;
                vt.queue_cv.notify_all();
            }
        }
    }
}

impl VoiceTrigger {
    fn call(&self, subtype: u16, words: &[u32], ret_len: usize) -> Result<(u32, KVec<u8>)> {
        let mut msg = KVec::with_capacity(words.len() * 4, GFP_KERNEL)?;
        for w in words {
            msg.extend_from_slice(&w.to_le_bytes(), GFP_KERNEL)?;
        }
        self.aop
            .epic_call_ret(&self.service, subtype, &msg, ret_len)
    }

    fn state(&self) -> Result<u32> {
        let (retcode, reply) = self.call(SUBTYPE_GET_PROPERTY, &[0, PROP_STATE], 4)?;
        if retcode != 0 {
            dev_err!(self.dev, "state not read: retcode {:#x}\n", retcode);
            return Err(EIO);
        }
        if reply.len() < 4 {
            dev_err!(self.dev, "short state reply: {} bytes\n", reply.len());
            return Err(EIO);
        }
        Ok(le_u32(&reply, 0))
    }

    /// Reads the engine's state until it is `want`, for up to [`STATE_WAIT_MS`].
    fn wait_state(&self, want: u32) -> Result {
        let start = Instant::<Monotonic>::now();
        loop {
            let state = self.state()?;
            if state == want {
                return Ok(());
            }
            if start.elapsed() >= Delta::from_millis(STATE_WAIT_MS) {
                dev_err!(
                    self.dev,
                    "engine in state {:#010x}, not {:#010x}\n",
                    state,
                    want
                );
                return Err(ETIMEDOUT);
            }
            fsleep(Delta::from_millis(STATE_POLL_MS));
        }
    }

    fn notify_revoked(&self) {
        self.queue.lock().revoked = true;
        self.queue_cv.notify_all();
    }

    /// Reads the engine's state until it is stopped ([`STATE_CONFIGURED`] or [`STATE_READY`]),
    /// for up to [`STATE_WAIT_MS`].
    fn wait_stopped_state(&self) -> Result {
        let start = Instant::<Monotonic>::now();
        loop {
            let state = self.state()?;
            if is_stopped_state(state) {
                return Ok(());
            }
            if start.elapsed() >= Delta::from_millis(STATE_WAIT_MS) {
                dev_err!(
                    self.dev,
                    "engine in state {:#010x}, not stopped ({:#010x}/{:#010x})\n",
                    state,
                    STATE_CONFIGURED,
                    STATE_READY
                );
                return Err(ETIMEDOUT);
            }
            fsleep(Delta::from_millis(STATE_POLL_MS));
        }
    }

    /// Sends start or reset and returns the firmware return code.
    fn control_retcode(&self, subtype: u16) -> Result<u32> {
        let (retcode, _) = self.call(subtype, &[0], REPLY_LEN)?;
        Ok(retcode)
    }

    /// Sends start or reset; both answer with a return code.
    fn control(&self, subtype: u16) -> Result {
        let retcode = self.control_retcode(subtype)?;
        if retcode != 0 {
            dev_err!(self.dev, "call {:#x} refused: {:#x}\n", subtype, retcode);
            return Err(EIO);
        }
        Ok(())
    }

    /// Resets the engine and confirms that it is in a stopped state
    /// ([`STATE_CONFIGURED`] or [`STATE_READY`]).
    fn reset_to_stopped(&self) -> Result {
        confirm_reset_with(
            || self.control_retcode(SUBTYPE_RESET),
            || self.wait_stopped_state(),
            || self.state(),
            |retcode| {
                dev_err!(
                    self.dev,
                    "call {:#x} refused: {:#x}\n",
                    SUBTYPE_RESET,
                    retcode
                )
            },
        )
    }

    /// Hands the engine `buf`. `Ok(false)`: the engine refused the model, and has no hold on
    /// the buffer. An error: the request may still reach the engine, which may then use it.
    fn configure(&self, buf: &Coherent<'static, [u8]>) -> Result<bool> {
        let args = ConfigureArgs {
            tx_addr: buf.dma_address(),
            tx_len: buf.size() as u32,
            ..Default::default()
        };
        let (retcode, reply) = self.aop.epic_command(
            &self.service,
            SUBTYPE_CONFIGURE,
            args.as_bytes(),
            CONFIGURE_INLINE_LEN,
            REPLY_LEN,
        )?;
        // The reply starts with the engine's own result.
        let engine = if reply.len() >= 4 {
            le_u32(&reply, 0)
        } else {
            u32::MAX
        };
        if retcode != 0 || engine != 0 {
            dev_err!(
                self.dev,
                "model refused: retcode {:#x}, engine {:#x}\n",
                retcode,
                engine
            );
            return Ok(false);
        }
        Ok(true)
    }

    /// Sets the power state of the engine's input on the audio service.
    fn input_power(&self, state: u32) -> Result {
        let audio = self.aop.service(b"aop-audio").ok_or(ENODEV)?;
        let sequence = self.power_sequence.fetch_add(1, Relaxed).wrapping_add(1);
        let req = InputPowerRequest::new(state, sequence);
        let retcode = self
            .aop
            .epic_call(&audio, AUDIO_SUBTYPE_WRAPPED_CALL, req.as_bytes())?;
        if retcode != 0 {
            dev_err!(self.dev, "input power state not set: {:#x}\n", retcode);
            return Err(EIO);
        }
        Ok(())
    }

    /// Stops the engine and its input. On failure the model buffer is kept for good.
    ///
    /// Also after a `listen` that failed past configure: the engine may hold the buffer then.
    fn stop(&self, eng: &mut Engine) {
        eng.stop_with(
            || {
                let _ = self.aop.set_sleep_wake(&self.service, None);
            },
            || {
                self.input_power(AUDIO_POWER_OFF).inspect_err(|e| {
                    dev_warn!(self.dev, "input not powered off: {:?}\n", e);
                })
            },
            || {
                self.reset_to_stopped().inspect_err(|e| {
                    dev_err!(
                        self.dev,
                        "engine not stopped ({:?}): its model buffer is kept\n",
                        e
                    );
                })
            },
            || self.privacy.release(),
            core::mem::forget,
        );
    }

    /// `model`, padded to the engine's buffer size.
    fn model_contents(model: &[u8]) -> Result<KVec<u8>> {
        if model.is_empty() {
            return Err(EINVAL);
        }
        if model.len() > MODEL_BUFFER_SIZE {
            return Err(EFBIG);
        }
        let mut contents = KVec::new();
        contents.extend_from_slice(model, GFP_KERNEL)?;
        contents.resize(MODEL_BUFFER_SIZE, 0, GFP_KERNEL)?;
        Ok(contents)
    }

    /// The new model's buffer, with the engine stopped and ready to be configured.
    fn prepare_configure(&self, contents: &[u8]) -> Result<Coherent<'static, [u8]>> {
        // SAFETY: `stop()` frees or leaks the buffer, and `VtResources::drop()`
        // runs it a last time before this device, a child of the AOP, unbinds.
        let buf = unsafe { self.aop.shared_buffer(contents) }?;
        let state = self.state()?;
        if state == STATE_RUNNING {
            self.control(SUBTYPE_RESET)?;
            self.wait_state(STATE_CONFIGURED)?;
        } else if state != STATE_READY && state != STATE_CONFIGURED {
            dev_warn!(
                self.dev,
                "engine in state {:#010x} before configure\n",
                state
            );
        }
        Ok(buf)
    }

    /// Starts listening with `model`, replacing the one in use. On failure nothing listens.
    fn listen(&self, model: &[u8]) -> Result {
        let contents = match Self::model_contents(model) {
            Ok(contents) => contents,
            Err(e) => {
                self.stop(&mut self.engine.lock());
                return Err(e);
            }
        };
        let mut eng = self.engine.lock();
        // Unbinding sets `gone` under this lock before the AOP goes: past this check the AOP's
        // children are still bound.
        if eng.gone {
            return Err(ENODEV);
        }
        let was_listening = eng.listening;
        let revoked = self.revoked.xchg(false, Acquire);
        let revoked_listener = was_listening && revoked;
        if eng.stop_unconfirmed() || revoked {
            self.stop(&mut eng);
            if eng.stop_unconfirmed() {
                if revoked {
                    self.revoked.store(true, Release);
                }
                if revoked_listener {
                    self.notify_revoked();
                }
                return Err(EBUSY);
            }
        }
        self.rearm_needed.store(false, Relaxed);
        {
            let mut q = self.queue.lock();
            q.failed = false;
            q.revoked = false;
        }
        if let Err(e) = self.privacy.acquire() {
            let notify_revoked = revoked_listener || (was_listening && self.revoked.load(Acquire));
            self.stop(&mut eng);
            if notify_revoked {
                self.notify_revoked();
            }
            return Err(e);
        }
        let buf = match self.prepare_configure(&contents) {
            Ok(buf) => buf,
            Err(e) => {
                self.stop(&mut eng);
                return Err(e);
            }
        };
        eng.listening = false;
        // The engine is stopped; from here it reads the new buffer.
        match self.configure(&buf) {
            Ok(true) => drop(eng.model.replace(buf)),
            Ok(false) => {
                // Refused; the input may still be powered for the model before.
                self.stop(&mut eng);
                return Err(EINVAL);
            }
            Err(e) => {
                // If the command may have reached the engine, never free `buf` and require a
                // confirmed reset before releasing privacy or re-listening.
                eng.on_configure_error(buf, e, core::mem::forget);
                self.stop(&mut eng);
                return Err(e);
            }
        }
        if let Err(e) = self.start(&mut eng) {
            self.stop(&mut eng);
            return Err(e);
        }
        if self.revoked.load(Acquire) {
            self.stop(&mut eng);
            if was_listening {
                self.notify_revoked();
            }
            return Err(EPIPE);
        }
        dev_info!(self.dev, "listening ({} byte model)\n", model.len());
        Ok(())
    }

    /// Starts the engine again with the model it holds: after a 110 s suspend-to-idle, J414s's
    /// engine reported nothing more until it was set up again. On failure nothing listens.
    fn rearm(&self, eng: &mut Engine) -> Result {
        let res = self.rearm_steps(eng);
        if res.is_err() {
            self.stop(eng);
        }
        res
    }

    fn rearm_steps(&self, eng: &mut Engine) -> Result {
        self.reset_to_stopped()?;
        let configured = match eng.model.as_ref() {
            Some(buf) => self.configure(buf),
            None => return Err(EINVAL),
        };
        match configured {
            Ok(true) => self.start(eng),
            Ok(false) => Err(EINVAL),
            Err(e) => {
                // If the command may have reached the engine, never free the model buffer and
                // require a confirmed reset before releasing privacy or re-listening.
                eng.on_rearm_configure_error(e, core::mem::forget);
                Err(e)
            }
        }
    }

    /// Starts the configured engine, its input and its wakeups.
    fn start(&self, eng: &mut Engine) -> Result {
        self.wait_state(STATE_CONFIGURED)?;
        self.control(SUBTYPE_START)?;
        self.wait_state(STATE_RUNNING)?;
        eng.listening = true;
        eng.input_on = true;
        self.input_power(AUDIO_POWER_RUNNING)?;
        self.aop
            .set_sleep_wake(&self.service, Some(self.dev.clone()))
    }
}

impl ReportListener for VoiceTrigger {
    fn process_report(&self, _subtype: u16, data: &[u8]) -> Result<()> {
        if data.len() < TriggerReport::LEN {
            return Err(EMSGSIZE);
        }
        let start_sample = le_u64(data, TriggerReport::START_SAMPLE);
        if le_u64(data, TriggerReport::AGE_SAMPLES) >= NEW_TRIGGER_MAX_AGE_SAMPLES {
            return Ok(());
        }
        let ev = Event {
            // SAFETY: reads a clock; callable in any context.
            boottime_ns: unsafe { bindings::ktime_get_boot_fast_ns() },
            aop_time_us: le_u64(data, TriggerReport::TIME_US),
            start_sample,
            score: le_u32(data, TriggerReport::SCORE),
            reserved: 0,
        };
        {
            let mut q = self.queue.lock();
            if q.last_start == Some(start_sample) {
                return Ok(());
            }
            q.last_start = Some(start_sample);
            q.push(ev);
        }
        self.queue_cv.notify_all();
        // SAFETY: `dev` is a valid device. A hard event also ends a suspend-to-idle; it does
        // nothing unless the device may wake the system.
        unsafe { bindings::pm_wakeup_dev_event(self.dev.as_raw(), 0, true) };
        Ok(())
    }
}

/// An open `/dev/aop-voicetrigger`.
struct VtFile {
    vt: Arc<VoiceTrigger>,
}

/// `/dev/aop-voicetrigger`.
#[pin_data]
struct VtMisc {
    vt: Arc<VoiceTrigger>,
}

#[vtable]
impl MiscDevice for VtMisc {
    type File = KBox<VtFile>;

    fn open(_file: &File, misc: &MiscDeviceRegistration<Self>) -> Result<KBox<VtFile>> {
        let file = KBox::new(VtFile { vt: misc.vt.clone() }, GFP_KERNEL)?;
        let vt = &file.vt;
        if vt.open.cmpxchg(false, true, Acquire).is_err() {
            return Err(EBUSY);
        }
        {
            let mut q = vt.queue.lock();
            q.head = 0;
            q.len = 0;
            q.last_start = None;
            q.failed = false;
            q.revoked = false;
        }
        Ok(file)
    }

    fn release(this: KBox<VtFile>, _file: &File) {
        let vt = &this.vt;
        {
            let mut eng = vt.engine.lock();
            vt.stop(&mut eng);
        }
        vt.open.store(false, Release);
    }

    fn read_iter(kiocb: Kiocb<'_, Self::File>, iov: &mut IovIterDest<'_>) -> Result<usize> {
        let vt = &kiocb.file().vt;
        if iov.len() < size_of::<Event>() {
            return Err(EINVAL);
        }
        // SAFETY: the kiocb is valid for the call and names the open file.
        let nonblock = unsafe { (*(*kiocb.as_raw()).ki_filp).f_flags } & O_NONBLOCK != 0;
        let mut out = KVec::with_capacity(EVENT_QUEUE_LEN * size_of::<Event>(), GFP_KERNEL)?;
        {
            let mut q = vt.queue.lock();
            while q.len == 0 {
                if q.gone {
                    return Err(ENODEV);
                }
                if q.revoked {
                    q.revoked = false;
                    return Err(EPIPE);
                }
                if q.failed {
                    q.failed = false;
                    return Err(EIO);
                }
                if nonblock {
                    return Err(EAGAIN);
                }
                if vt.queue_cv.wait_interruptible(&mut q) {
                    return Err(ERESTARTSYS);
                }
            }
            while out.len() + size_of::<Event>() <= iov.len() {
                let Some(ev) = q.pop() else { break };
                // Within the capacity reserved above: no allocation under the lock.
                out.extend_from_slice(ev.as_bytes(), GFP_ATOMIC)?;
            }
        }
        // Only whole records count as read; the rest go back in front, to be read again.
        let copied = iov.copy_to_iter(&out) / size_of::<Event>() * size_of::<Event>();
        if copied < out.len() {
            let mut q = vt.queue.lock();
            for rec in out[copied..].chunks_exact(size_of::<Event>()).rev() {
                q.push_front(Event {
                    boottime_ns: le_u64(rec, 0),
                    aop_time_us: le_u64(rec, 8),
                    start_sample: le_u64(rec, 16),
                    score: le_u32(rec, 24),
                    reserved: le_u32(rec, 28),
                });
            }
            drop(q);
            vt.queue_cv.notify_all();
        }
        match copied {
            0 => Err(EFAULT),
            n => Ok(n),
        }
    }

    fn poll(file: &VtFile, f: &File, table: &PollTable<'_>) -> u32 {
        let vt = &file.vt;
        table.register_wait(f, &vt.queue_cv);
        let q = vt.queue.lock();
        if q.len > 0 {
            bindings::POLLIN | bindings::POLLRDNORM
        } else if q.gone {
            bindings::POLLERR | bindings::POLLHUP
        } else if q.failed || q.revoked {
            bindings::POLLERR
        } else {
            0
        }
    }

    fn write_iter(kiocb: Kiocb<'_, Self::File>, iov: &mut IovIterSource<'_>) -> Result<usize> {
        let vt = &kiocb.file().vt;
        let len = iov.len();
        let model = (|| {
            if len > MODEL_BUFFER_SIZE {
                return Err(EFBIG);
            }
            let mut model = KVec::new();
            iov.copy_from_iter_vec(&mut model, GFP_KERNEL)?;
            if model.len() != len {
                return Err(EFAULT);
            }
            Ok(model)
        })();
        match model {
            // listen() stops the engine on its own errors.
            Ok(model) => vt.listen(&model).map(|()| len),
            Err(e) => {
                // On any error nothing listens: also when the model never reached the engine.
                vt.stop(&mut vt.engine.lock());
                Err(e)
            }
        }
    }
}

/// Driver-owned resources torn down only after `misc` has deregistered.
struct VtResources {
    vt: Arc<VoiceTrigger>,
    listener_added: bool,
    wakeup_inited: bool,
}

impl Drop for VtResources {
    fn drop(&mut self) {
        // The file may stay open past the unbind; it only finds the device gone.
        let vt = &self.vt;
        {
            let mut eng = vt.engine.lock();
            vt.stop(&mut eng);
            eng.gone = true;
        }
        vt.privacy.shutdown();
        vt.workqueue.drain();
        if self.listener_added {
            vt.aop.remove_report_listener(&vt.service, SUBTYPE_TRIGGER);
        }
        if self.wakeup_inited {
            // SAFETY: `vt.dev` is a valid device, held by the reference.
            unsafe { bindings::device_init_wakeup(vt.dev.as_raw(), false) };
        }
        vt.queue.lock().gone = true;
        vt.queue_cv.notify_all();
    }
}

#[pin_data]
struct VtDriver {
    /// Declared first with no outer `Drop`/`PinnedDrop`, so Rust drops `misc`
    /// (`misc_deregister()`) before `VtResources::drop()` runs.
    #[pin]
    misc: MiscDeviceRegistration<VtMisc>,
    res: VtResources,
}

/// # Safety
///
/// Called by the PM core with a bound voice trigger device.
unsafe extern "C" fn vt_resume(dev: *mut bindings::device) -> c_int {
    // SAFETY: by this function's contract, drvdata is the `VtDriver` probe made.
    let drv = unsafe { &*bindings::dev_get_drvdata(dev).cast::<VtDriver>() };
    // The AOP, the parent, has resumed. Its calls block, so the engine is set up off the resume
    // path; an item already queued is enough.
    drv.res.vt.rearm_needed.store(true, Relaxed);
    let _ = drv.res.vt.workqueue.enqueue(drv.res.vt.clone());
    0
}

/// # Safety
///
/// Called by the PM core with a bound voice trigger device.
unsafe extern "C" fn vt_suspend(dev: *mut bindings::device) -> c_int {
    // SAFETY: by this function's contract, drvdata is the `VtDriver` probe made.
    let drv = unsafe { &*bindings::dev_get_drvdata(dev).cast::<VtDriver>() };
    // A sleep does not begin while the engine is being set up after the last resume.
    drv.res.vt.workqueue.drain();
    0
}

static VT_PM_OPS: bindings::dev_pm_ops = bindings::dev_pm_ops {
    suspend: Some(vt_suspend),
    resume: Some(vt_resume),
    freeze: Some(vt_suspend),
    thaw: Some(vt_resume),
    poweroff: Some(vt_suspend),
    restore: Some(vt_resume),
    // SAFETY: all-zero is a valid `dev_pm_ops`: no callbacks.
    ..unsafe { core::mem::zeroed() }
};

impl platform::Driver for VtDriver {
    type IdInfo = ();
    type Data<'bound> = VtDriver;

    fn pm_ops() -> Option<&'static bindings::dev_pm_ops> {
        Some(&VT_PM_OPS)
    }

    fn probe<'bound>(
        pdev: &'bound platform::Device<Core<'_>>,
        _info: Option<&'bound ()>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
        let res = (|| -> Result<VtResources> {
            let dev = pdev.as_ref();
            // SAFETY: This binds only to the service device the AOP core registers, by its
            // name, and `pdev` is being probed.
            let aop = unsafe { <dyn AOP>::from_child(dev) }?;
            // The engine takes its model by command, which this firmware's EPIC does not carry.
            if !aop.has_epic_commands() {
                return Err(ENODEV);
            }
            // SAFETY: `dev` is valid; the AOP core attached the service record as the platform data
            // of every service device it registers.
            let service = unsafe { (*dev.as_raw()).platform_data.cast::<EPICService>() };
            if service.is_null() {
                return Err(ENODEV);
            }
            // SAFETY: The record lives as long as this device.
            let service = unsafe { *service };

            let workqueue = OwnedQueue::new_ordered(c_str!("aop_voicetrigger"))?;
            let vt = Arc::pin_init(
                pin_init!(VoiceTrigger {
                    dev: dev.into(),
                    aop: aop.clone(),
                    service,
                    engine <- new_mutex!(Engine::new()),
                    queue <- new_spinlock!(EventQueue {
                        events: [Event::default(); EVENT_QUEUE_LEN],
                        head: 0,
                        len: 0,
                        last_start: None,
                        gone: false,
                        failed: false,
                        revoked: false,
                    }),
                    queue_cv <- new_poll_condvar!(),
                    open: Atomic::new(false),
                    power_sequence: Atomic::new(0),
                    rearm_needed: Atomic::new(false),
                    revoked: Atomic::new(false),
                    privacy: VtPrivacy::new(),
                    workqueue,
                    resume_work <- new_work!("VoiceTrigger::resume_work"),
                }),
                GFP_KERNEL,
            )?;
            // Some firmware rejects PROP_STATE at probe (J715, 27.2). Registration
            // needs no engine state. Read it in prepare_configure() on a model write.
            let mut res = VtResources {
                vt,
                listener_added: false,
                wakeup_inited: false,
            };
            res.vt.privacy.init(&res.vt.dev, &res.vt, vt_privacy_revoke_cb)?;
            res.vt
                .aop
                .add_report_listener(res.vt.service, SUBTYPE_TRIGGER, res.vt.clone())?;
            res.listener_added = true;
            // A detection wakes the system by default, as on macOS; power/wakeup turns it off.
            // SAFETY: `res.vt.dev` is the valid device being probed.
            to_result(unsafe { bindings::device_init_wakeup(res.vt.dev.as_raw(), true) })?;
            res.wakeup_inited = true;
            Ok(res)
        })();

        // Initialize `res` first so `/dev/aop-voicetrigger` is only exposed once
        // privacy, report listener, and wakeup are ready; if `misc` registration
        // fails, `try_pin_init!` drops `res` cleanly.
        let vt = res.as_ref().map(|res| res.vt.clone()).map_err(|e| *e);
        try_pin_init!(VtDriver {
            res: res?,
            // SAFETY: The driver core drops the driver data, and with it the registration,
            // when the device unbinds.
            misc <- unsafe {
                MiscDeviceRegistration::register(
                    MiscDeviceOptions {
                        name: c_str!("aop-voicetrigger"),
                    },
                    try_pin_init!(VtMisc { vt: vt? }),
                )
            },
        })
    }
}

module_platform_driver! {
    type: VtDriver,
    name: "aop_voicetrigger",
    description: "Apple AOP voice trigger",
    license: "Dual MIT/GPL",
    alias: ["platform:aop_voicetrigger"],
}


#[kunit_tests(apple_aop_voicetrigger)]
mod tests {
    use super::*;
    use core::cell::RefCell;

    struct OrderGuard<'a> {
        tag: u8,
        drop_log: &'a RefCell<KVec<u8>>,
    }

    impl<'a> OrderGuard<'a> {
        fn new(
            tag: u8,
            init_log: &'a RefCell<KVec<u8>>,
            drop_log: &'a RefCell<KVec<u8>>,
            fail: bool,
        ) -> Result<Self> {
            let _ = init_log.borrow_mut().push(tag, GFP_KERNEL);
            if fail {
                return Err(ENOMEM);
            }
            Ok(Self { tag, drop_log })
        }
    }

    impl Drop for OrderGuard<'_> {
        fn drop(&mut self) {
            let _ = self.drop_log.borrow_mut().push(self.tag, GFP_KERNEL);
        }
    }

    #[pin_data]
    struct TwoPhase<'a> {
        #[pin]
        misc_like: OrderGuard<'a>,
        res_like: OrderGuard<'a>,
    }

    #[test]
    fn test_pm_ops_covers_sleep_and_hibernation() {
        assert!(VT_PM_OPS.suspend.is_some());
        assert!(VT_PM_OPS.resume.is_some());
        assert!(VT_PM_OPS.freeze.is_some());
        assert!(VT_PM_OPS.thaw.is_some());
        assert!(VT_PM_OPS.poweroff.is_some());
        assert!(VT_PM_OPS.restore.is_some());
    }

    #[test]
    fn test_pin_data_init_and_drop_order_without_outer_drop() {
        let init_log = RefCell::new(KVec::new());
        let drop_log = RefCell::new(KVec::new());
        let init_ref = &init_log;
        let drop_ref = &drop_log;
        {
            let drv = KBox::pin_init(
                try_pin_init!(TwoPhase {
                    res_like: OrderGuard::new(2, init_ref, drop_ref, false)?,
                    misc_like: OrderGuard::new(1, init_ref, drop_ref, false)?,
                }),
                GFP_KERNEL,
            );
            assert!(drv.is_ok());
        }
        // `res_like` (2) initializes before `misc_like` (1); on drop,
        // `misc_like` (1, declared first) drops before `res_like` (2).
        assert_eq!(init_log.borrow().as_slice(), &[2, 1]);
        assert_eq!(drop_log.borrow().as_slice(), &[1, 2]);
    }

    #[test]
    fn test_pin_data_unwinds_res_when_misc_init_fails() {
        let init_log = RefCell::new(KVec::new());
        let drop_log = RefCell::new(KVec::new());
        let init_ref = &init_log;
        let drop_ref = &drop_log;
        let drv = KBox::pin_init(
            try_pin_init!(TwoPhase {
                res_like: OrderGuard::new(2, init_ref, drop_ref, false)?,
                misc_like: OrderGuard::new(1, init_ref, drop_ref, true)?,
            }),
            GFP_KERNEL,
        );
        assert!(drv.is_err());
        assert_eq!(init_log.borrow().as_slice(), &[2, 1]);
        assert_eq!(drop_log.borrow().as_slice(), &[2]);
    }

    struct DummyModel<'a> {
        dropped: &'a RefCell<u32>,
    }

    impl Drop for DummyModel<'_> {
        fn drop(&mut self) {
            *self.dropped.borrow_mut() += 1;
        }
    }

    #[test]
    fn test_failed_reset_keeps_reset_pending_and_withholds_privacy() {
        let dropped = RefCell::new(0u32);
        let mut eng = EngineState::new();
        eng.model = Some(DummyModel { dropped: &dropped });
        eng.listening = true;
        eng.input_on = true;
        assert!(!eng.stop_unconfirmed());
        assert!(eng.needs_revoke_stop());

        let mut power_off_calls = 0u32;
        let mut reset_calls = 0u32;
        let mut release_calls = 0u32;
        let mut leaked = 0u32;

        // First stop powers off input, but SUBTYPE_RESET times out: model is leaked and
        // reset_pending stays true so privacy is not released.
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Err(ETIMEDOUT)
            },
            || release_calls += 1,
            |m| {
                leaked += 1;
                core::mem::forget(m);
            },
        );
        assert!(!eng.listening);
        assert!(!eng.input_on);
        assert!(eng.model.is_none());
        assert!(eng.reset_pending);
        assert!(eng.stop_unconfirmed());
        assert!(eng.needs_revoke_stop());
        assert_eq!((power_off_calls, reset_calls, release_calls, leaked), (1, 1, 0, 1));
        assert_eq!(*dropped.borrow(), 0);

        // Second stop (e.g. release(), invalid write(), or unbind) must NOT hit the idle
        // fast-path and release privacy; it must retry reset without spurious power-off.
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Err(EIO)
            },
            || release_calls += 1,
            |m| {
                leaked += 1;
                core::mem::forget(m);
            },
        );
        assert!(eng.reset_pending);
        assert!(eng.stop_unconfirmed());
        assert_eq!((power_off_calls, reset_calls, release_calls, leaked), (1, 2, 0, 1));

        // Third stop confirms reset and finally releases privacy.
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Ok(())
            },
            || release_calls += 1,
            |m| {
                leaked += 1;
                core::mem::forget(m);
            },
        );
        assert!(!eng.reset_pending);
        assert!(!eng.stop_unconfirmed());
        assert!(!eng.needs_revoke_stop());
        assert_eq!((power_off_calls, reset_calls, release_calls, leaked), (1, 3, 1, 1));
    }

    #[test]
    fn test_configure_timeout_sets_reset_pending_and_forces_reset() {
        let dropped = RefCell::new(0u32);
        let mut eng = EngineState::new();
        let mut leaked = 0u32;
        let mut power_off_calls = 0u32;
        let mut reset_calls = 0u32;
        let mut release_calls = 0u32;

        // First listen: configure() times out (may_have_reached == true).
        eng.on_configure_error(DummyModel { dropped: &dropped }, ETIMEDOUT, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        assert!(eng.reset_pending);
        assert!(eng.stop_unconfirmed());
        assert_eq!((leaked, *dropped.borrow()), (1, 0));

        // Immediate stop() must issue SUBTYPE_RESET and withhold privacy if reset fails.
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Err(ETIMEDOUT)
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(eng.reset_pending);
        assert_eq!((power_off_calls, reset_calls, release_calls), (0, 1, 0));

        // Confirmed retry clears reset_pending and releases privacy.
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Ok(())
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(!eng.reset_pending);
        assert_eq!((power_off_calls, reset_calls, release_calls), (0, 2, 1));

        // Pre-ring error (EAGAIN): buffer drops normally, no reset needed, privacy releases.
        eng.on_configure_error(DummyModel { dropped: &dropped }, EAGAIN, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        assert!(!eng.reset_pending);
        assert_eq!((leaked, *dropped.borrow()), (1, 1));
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Ok(())
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert_eq!((power_off_calls, reset_calls, release_calls), (0, 2, 2));
    }

    #[test]
    fn test_rearm_configure_error_and_input_power_off_retry() {
        let dropped = RefCell::new(0u32);
        let mut eng = EngineState::new();
        eng.model = Some(DummyModel { dropped: &dropped });
        eng.listening = true;
        eng.input_on = true;

        let mut leaked = 0u32;
        eng.on_rearm_configure_error(ETIMEDOUT, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        assert!(eng.reset_pending);
        assert!(eng.model.is_none());
        assert_eq!((leaked, *dropped.borrow()), (1, 0));

        // Reset succeeds, but input power-off fails: privacy stays held and revoke/re-listen
        // still see stop_unconfirmed.
        let mut power_off_calls = 0u32;
        let mut reset_calls = 0u32;
        let mut release_calls = 0u32;
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Err(EIO)
            },
            || {
                reset_calls += 1;
                Ok(())
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(!eng.listening);
        assert!(!eng.reset_pending);
        assert!(eng.input_on);
        assert!(eng.stop_unconfirmed());
        assert!(eng.needs_revoke_stop());
        assert_eq!((power_off_calls, reset_calls, release_calls), (1, 1, 0));

        // Retry powers off input cleanly without redundant reset and releases privacy.
        eng.stop_with(
            || {},
            || {
                power_off_calls += 1;
                Ok(())
            },
            || {
                reset_calls += 1;
                Ok(())
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(!eng.input_on);
        assert!(!eng.stop_unconfirmed());
        assert!(!eng.needs_revoke_stop());
        assert_eq!((power_off_calls, reset_calls, release_calls), (2, 1, 1));
    }

    #[test]
    fn test_unconfigured_engine_configure_error_recovers_in_state_ready() {
        assert!(is_stopped_state(STATE_READY));
        assert!(is_stopped_state(STATE_CONFIGURED));
        assert!(!is_stopped_state(STATE_RUNNING));
        assert!(!is_stopped_state(0));

        let dropped = RefCell::new(0u32);
        let mut eng = EngineState::new();
        let mut leaked = 0u32;

        // First configure() fails with EIO (e.g. AOP ring full before anything
        // reached the firmware): engine has no model and stays in STATE_READY.
        eng.on_configure_error(DummyModel { dropped: &dropped }, EIO, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        assert!(eng.reset_pending);
        assert!(eng.stop_unconfirmed());
        assert_eq!((leaked, *dropped.borrow()), (1, 0));

        // Case 1: SUBTYPE_RESET succeeds and the engine remains in STATE_READY.
        let mut release_calls = 0u32;
        let mut refused_calls = 0u32;
        eng.stop_with(
            || {},
            || Ok(()),
            || {
                confirm_reset_with(
                    || Ok(0),
                    || {
                        if is_stopped_state(STATE_READY) {
                            Ok(())
                        } else {
                            Err(ETIMEDOUT)
                        }
                    },
                    || unreachable!(),
                    |_| refused_calls += 1,
                )
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(!eng.reset_pending);
        assert!(!eng.stop_unconfirmed());
        assert_eq!((release_calls, refused_calls), (1, 0));

        // Case 2: firmware refuses SUBTYPE_RESET because no model was loaded,
        // and follow-up state read reports STATE_READY.
        eng.on_configure_error(DummyModel { dropped: &dropped }, EIO, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        assert!(eng.reset_pending);
        eng.stop_with(
            || {},
            || Ok(()),
            || {
                confirm_reset_with(
                    || Ok(0xe000_02c2),
                    || unreachable!(),
                    || Ok(STATE_READY),
                    |_| refused_calls += 1,
                )
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(!eng.reset_pending);
        assert!(!eng.stop_unconfirmed());
        assert_eq!((release_calls, refused_calls), (2, 0));

        // Case 3: firmware refuses SUBTYPE_RESET when engine is already in
        // STATE_CONFIGURED (stopped with a model): state read confirms stopped.
        eng.on_configure_error(DummyModel { dropped: &dropped }, EIO, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        assert!(eng.reset_pending);
        eng.stop_with(
            || {},
            || Ok(()),
            || {
                confirm_reset_with(
                    || Ok(0xe000_02c2),
                    || unreachable!(),
                    || Ok(STATE_CONFIGURED),
                    |_| refused_calls += 1,
                )
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(!eng.reset_pending);
        assert!(!eng.stop_unconfirmed());
        assert_eq!((release_calls, refused_calls), (3, 0));

        // Case 4: firmware refuses SUBTYPE_RESET while engine is still running;
        // stop stays unconfirmed and privacy is withheld.
        eng.on_configure_error(DummyModel { dropped: &dropped }, ETIMEDOUT, |m| {
            leaked += 1;
            core::mem::forget(m);
        });
        eng.stop_with(
            || {},
            || Ok(()),
            || {
                confirm_reset_with(
                    || Ok(0xe000_02c2),
                    || unreachable!(),
                    || Ok(STATE_RUNNING),
                    |_| refused_calls += 1,
                )
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(eng.reset_pending);
        assert!(eng.stop_unconfirmed());
        assert_eq!((release_calls, refused_calls), (3, 1));

        // Case 5: firmware refuses SUBTYPE_RESET and follow-up state read fails;
        // stop stays unconfirmed and privacy is withheld.
        eng.stop_with(
            || {},
            || Ok(()),
            || {
                confirm_reset_with(
                    || Ok(0xe000_02c2),
                    || unreachable!(),
                    || Err(EIO),
                    |_| refused_calls += 1,
                )
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(eng.reset_pending);
        assert!(eng.stop_unconfirmed());
        assert_eq!((release_calls, refused_calls), (3, 2));

        // Case 6: transport error on SUBTYPE_RESET never trusts a state read.
        let mut state_reads = 0u32;
        eng.stop_with(
            || {},
            || Ok(()),
            || {
                confirm_reset_with(
                    || Err(ETIMEDOUT),
                    || unreachable!(),
                    || {
                        state_reads += 1;
                        Ok(STATE_READY)
                    },
                    |_| refused_calls += 1,
                )
            },
            || release_calls += 1,
            |m| core::mem::forget(m),
        );
        assert!(eng.reset_pending);
        assert_eq!((release_calls, refused_calls, state_reads), (3, 2, 0));
    }
}
