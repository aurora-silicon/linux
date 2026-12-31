// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple AOP accelerometer and gyroscope driver
//!
//! The Always-On Processor reads the machine's inertial sensor and reports
//! acceleration and angular rate as two services, one fake-HID report per
//! sample. A service starts reporting once it has been sent the machine's
//! three calibration packets and a report interval.
//!
//! The reports run only while someone reads them: while a buffer is enabled,
//! or until direct reads go quiet for a short idle window. Calibration is sent
//! once per AOP boot (not on every start), and with nobody reading the reports
//! stay off, as macOS keeps them (its accel and gyro drivers sit at report
//! interval 0 on an idle desktop), so the AOP does not wake the application
//! processor 50 times a second per sensor.

use core::{
    ffi::{c_char, c_int, c_void},
    marker::PhantomPinned,
    mem, ptr,
};

use kernel::{
    bindings, c_str,
    device::{self, Bound, Core},
    devres, module_platform_driver, new_delayed_work, new_mutex, new_spinlock, of, platform,
    prelude::*,
    soc::apple::aop::{self, EPICService, FakehidListener, FakehidRegistration, AOP},
    sync::{
        aref::ARef,
        atomic::{Atomic, Relaxed},
        Arc, Mutex, SpinLock,
    },
    time::{self, delay::fsleep, Delta, Instant, Monotonic},
    types::{ForeignOwnable, Opaque},
    workqueue::{self, impl_has_delayed_work, DelayedWork, Work, WorkItem},
};

/// The EPIC notification that writes a property of a sensor service.
const SUBTYPE_SET_PROPERTY: u16 = 4;
/// The report interval property, in microseconds. Zero stops the reports.
const PROP_INTERVAL: u32 = 0;
/// The properties macOS 27.2.1 sends an M5 (T8142) service around the report
/// interval: 0x3d = 2 after the calibration, and 0x16 = 1, 0x5c = 0 before
/// it; to stop, 0x16 = 0, 0x5c = 0 before the zero interval. Without them
/// an M5 service takes the calibration and the interval and never reports.
const PROP_MODE: u32 = 0x3d;
const MODE_ON: u32 = 2;
/// The batch interval, in microseconds: the firmware holds the reports back
/// for this long and sends them together.
const PROP_BATCH: u32 = 0x16;
const PROP_RAW: u32 = 0x5c;

/// A property write: the property and its value.
type Write = (u32, u32);

/// The most reports the firmware sends together. With a longer batch interval
/// they still come 25 at a time, at 100 Hz as at 800 Hz (J714c).
const BATCH_MAX: u32 = 25;

/// The free fall event until someone sets it otherwise: every sample below 0.4 g for 80 ms.
const FALL_LIMIT: i32 = 26_214;
const FALL_PERIOD_US: u32 = 80_000;
/// The longest period the event takes, in seconds.
const FALL_PERIOD_MAX_S: i32 = 10;

/// The M5's companion properties before the zero interval of a stop.
const STOP_COMPANIONS: [Write; 2] = [(PROP_BATCH, 0), (PROP_RAW, 0)];

/// Makes the writes of a start with `set`: the companion properties, then
/// the interval. A write that fails may still have been applied (a lost
/// reply), and those before it were, so on the first failure `undo` stops
/// the reports, best effort, and that error is returned.
fn start_or_undo<E>(
    companions: &[Write],
    interval: Write,
    mut set: impl FnMut(Write) -> Result<(), E>,
    undo: impl FnOnce(),
) -> Result<(), E> {
    let ret = companions
        .iter()
        .try_for_each(|&w| set(w))
        .and_then(|()| set(interval));
    if ret.is_err() {
        undo();
    }
    ret
}

/// How a service's reports are started, chosen by its compatible.
struct Protocol {
    /// The rates the reports can be started at, in Hz.
    rates_hz: &'static [i32],
    /// The rate until someone sets another one.
    default_hz: i32,
    /// Send the companion properties around the interval.
    companions: bool,
    /// The packets are known to give the time of the sample.
    packet_time: bool,
}

/// Calibration, then the interval: 50 Hz.
static PROTOCOL_V1: Protocol = Protocol {
    rates_hz: &[50],
    default_hz: 50,
    companions: false,
    packet_time: false,
};

/// The M5 (T8142) firmware: the companion properties, and 100 Hz, the
/// interval macOS sends (10000 us, from the AOP message trace). The sensor
/// runs at 800 Hz whatever the interval; the firmware passes on every sample
/// or every second, fourth or eighth one.
static PROTOCOL_T8142: Protocol = Protocol {
    rates_hz: &[100, 200, 400, 800],
    default_hz: 100,
    companions: true,
    packet_time: true,
};
/// The longest the reading of the two clocks may take to be used at once, and
/// how often it is tried.
const CLOCK_GAP_NS: i64 = 1_000;
const CLOCK_TRIES: usize = 4;
/// How long a direct read waits for the first report of a fresh start.
const FIRST_SAMPLE_MS: i64 = 200;
const FIRST_SAMPLE_POLL_MS: i64 = 5;
/// How long reports stay on after the last direct read without a buffer, so
/// multi-axis X/Y/Z reads and polling callers share one running stream instead
/// of starting and stopping the service on every sysfs read.
const DIRECT_IDLE_MS: i64 = 2_000;
/// The calibration properties of a service and the device tree properties the
/// bootloader fills them from. They are written in this order, before the
/// report interval.
const CALIBRATION: [(u32, &CStr); 3] = [
    (75, c_str!("apple,range-intrinsic-cal")),
    (76, c_str!("apple,nominal-extrinsic-cal")),
    (77, c_str!("apple,range-extrinsic-cal")),
];
/// A sample report is 22 bytes; X, Y and Z are signed little-endian 32-bit
/// values in 1/65536 of the sensor's unit (g or degrees per second), starting
/// at byte 6. The other bytes carry no sample.
const REPORT_LEN: usize = 22;
const XYZ_OFFSET: usize = 6;
/// The status a calibration write is answered with when the service already
/// holds a calibration from an earlier start in the same AOP boot, as after a
/// rebind or a resume. The firmware keeps that calibration, so the reports can
/// be started without it.
const STATUS_UNSUPPORTED: u32 = 0xe000_02c7;

/// What the status of a calibration write means for the start of the reports.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum CalStatus {
    /// The firmware took the packet.
    Taken,
    /// The firmware holds a calibration from an earlier start.
    Held,
    /// Anything else: the reports are not started.
    Refused,
}

fn cal_status(status: u32) -> CalStatus {
    match status {
        0 => CalStatus::Taken,
        STATUS_UNSUPPORTED => CalStatus::Held,
        _ => CalStatus::Refused,
    }
}

/// What one of the two services measures.
struct Kind {
    name: &'static CStr,
    chan_type: u32,
    /// The size of one raw count in m/s^2 or rad/s, in billionths.
    scale_nano: i32,
    protocol: &'static Protocol,
}

/// 9.80665 / 65536 m/s^2 per count.
static ACCEL: Kind = Kind {
    name: c"aop-sensors-accel",
    chan_type: bindings::BINDINGS_IIO_ACCEL,
    scale_nano: 149_638,
    protocol: &PROTOCOL_V1,
};

static ACCEL_T8142: Kind = Kind {
    name: c"aop-sensors-accel",
    chan_type: bindings::BINDINGS_IIO_ACCEL,
    scale_nano: 149_638,
    protocol: &PROTOCOL_T8142,
};

/// pi / (180 * 65536) rad/s per count.
static GYRO: Kind = Kind {
    name: c"aop-sensors-gyro",
    chan_type: bindings::BINDINGS_IIO_ANGL_VEL,
    scale_nano: 266,
    protocol: &PROTOCOL_V1,
};

static GYRO_T8142: Kind = Kind {
    name: c"aop-sensors-gyro",
    chan_type: bindings::BINDINGS_IIO_ANGL_VEL,
    scale_nano: 266,
    protocol: &PROTOCOL_T8142,
};

/// The report interval of a rate, in microseconds.
fn interval_us(hz: i32) -> u32 {
    1_000_000 / hz.unsigned_abs().max(1)
}

/// The batch interval for `reports` at a time, in microseconds. 1 is what
/// macOS writes and sends every report by itself.
fn batch_us(reports: u32, hz: i32) -> u32 {
    if reports > 1 {
        reports * interval_us(hz)
    } else {
        1
    }
}

/// Decodes a sample report into its X, Y and Z counts.
fn decode(report: &[u8]) -> Option<[i32; 3]> {
    if report.len() != REPORT_LEN {
        return None;
    }
    let axis = |i: usize| {
        let at = XYZ_OFFSET + 4 * i;
        i32::from_le_bytes([report[at], report[at + 1], report[at + 2], report[at + 3]])
    };
    Some([axis(0), axis(1), axis(2)])
}

fn le_u32(bytes: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(bytes.get(at..at + 4)?.try_into().ok()?))
}

/// Returns the packet for location 0 of a calibration property.
///
/// The property is a container: byte 3 is 1 and byte 2 counts the entries
/// that follow the 4-byte header. Each entry is a little-endian 32-bit
/// location and length, then that many bytes of packet.
fn location0_packet(prop: &[u8]) -> Option<&[u8]> {
    if prop.len() < 4 || prop[3] != 1 {
        return None;
    }
    let mut at = 4;
    for _ in 0..prop[2] {
        let location = le_u32(prop, at)?;
        let len = usize::try_from(le_u32(prop, at + 4)?).ok()?;
        let start = at + 8;
        let packet = prop.get(start..start.checked_add(len)?)?;
        if location == 0 {
            return Some(packet);
        }
        at = start + len;
    }
    None
}

/// What a stream state change requires from the service.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SyncAction {
    None,
    /// Enable reports; send calibration packets first when `calibrate` is true.
    Start {
        calibrate: bool,
    },
    Stop,
}

/// Outcome of checking the direct-read idle deadline.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum IdleStep {
    /// No direct-read hold to expire.
    Ignore,
    /// More reads extended the deadline; re-arm the work for this many ms.
    RearmMs(u32),
    /// The deadline passed; stop the reports if nothing else wants them.
    Expire,
}

/// Who wants the reports of a service and whether calibration has already been
/// sent in this AOP boot.
struct Stream<T> {
    /// Calibration has been accepted or confirmed held in this AOP boot.
    calibrated: bool,
    /// A buffer is enabled.
    buffer_on: bool,
    /// The free fall event is enabled.
    event_on: bool,
    /// Reports are held on for recent direct reads until this deadline.
    direct_until: Option<T>,
    /// A start for a direct read failed with this error; direct reads return
    /// it without another try until this deadline.
    failed_until: Option<(T, Error)>,
    /// Set across system sleep and after unbind: no reports.
    parked: bool,
    /// The reports are currently enabled (interval != 0).
    active: bool,
}

impl<T> Stream<T> {
    const fn new() -> Self {
        Self {
            calibrated: false,
            buffer_on: false,
            event_on: false,
            direct_until: None,
            failed_until: None,
            parked: false,
            active: false,
        }
    }

    fn want(&self) -> bool {
        !self.parked && (self.buffer_on || self.event_on || self.direct_until.is_some())
    }

    /// How many reports the firmware may gather. The IIO core sets the watermark `asked` for
    /// before it enables the buffer, and leaves it when that fails.
    fn batch(&self, asked: u32) -> u32 {
        if self.buffer_on && !self.event_on {
            asked
        } else {
            1
        }
    }

    fn next_action(&self) -> SyncAction {
        match (self.want(), self.active) {
            (true, false) => SyncAction::Start {
                calibrate: !self.calibrated,
            },
            (false, true) => SyncAction::Stop,
            _ => SyncAction::None,
        }
    }

    /// Evaluates the direct-read idle deadline given the milliseconds left
    /// until it expires (`<= 0` once expired).
    fn check_idle(&mut self, remaining_ms: i64) -> IdleStep {
        if self.direct_until.is_none() {
            return IdleStep::Ignore;
        }
        if self.parked || self.buffer_on {
            self.direct_until = None;
            return IdleStep::Ignore;
        }
        if remaining_ms > 0 {
            IdleStep::RearmMs(remaining_ms.clamp(1, DIRECT_IDLE_MS) as u32)
        } else {
            self.direct_until = None;
            IdleStep::Expire
        }
    }

    /// Returns the error of a failed start for as long as direct reads back
    /// off from it, given the milliseconds left until they may try again
    /// (`<= 0` once they may).
    fn check_backoff(&mut self, remaining_ms: i64) -> Option<Error> {
        if remaining_ms <= 0 {
            self.failed_until = None;
        }
        self.failed_until.as_ref().map(|(_, e)| *e)
    }
}

/// Starts and stops the reports of one service.
#[pin_data]
struct Control {
    dev: ARef<device::Device>,
    aop: Arc<dyn AOP>,
    service: EPICService,
    packets: [KVec<u8>; 3],
    /// How the reports are started.
    protocol: &'static Protocol,
    /// The rate of the next start, in Hz: one of the protocol's. Changed under the stream lock.
    rate_hz: Atomic<i32>,
    /// How many reports the next start for a buffer asks for at a time: the
    /// buffer's watermark, at most `BATCH_MAX`, and 1 while no buffer or the free fall event
    /// is on.
    batch: Atomic<u32>,
    /// Counts the starts of the reports: samples from different ones don't follow each other.
    starts: Atomic<u32>,
    /// Serializes starting and stopping the reports.
    #[pin]
    stream: Mutex<Stream<Instant<Monotonic>>>,
    /// Stops direct-read reports once reads go quiet.
    #[pin]
    idle_work: DelayedWork<Control>,
}

impl_has_delayed_work! {
    impl HasDelayedWork<Self> for Control { self.idle_work }
}

impl Control {
    fn new(
        dev: &device::Device,
        aop: Arc<dyn AOP>,
        service: EPICService,
        protocol: &'static Protocol,
    ) -> Result<Arc<Self>> {
        let node = dev.fwnode().ok_or(ENODEV)?;
        let mut packets = [KVec::new(), KVec::new(), KVec::new()];
        for ((property, name), packet) in CALIBRATION.iter().zip(packets.iter_mut()) {
            if !node.property_present(name) {
                dev_info!(dev, "no {:?} from the bootloader, sensor left off\n", name);
                return Err(ENODEV);
            }
            let len = node.property_count_elem::<u8>(name)?;
            let prop = node
                .property_read_array_vec::<u8>(name, len)?
                .required_by(dev)?;
            let Some(data) = location0_packet(&prop) else {
                dev_err!(dev, "{:?} holds no calibration for location 0\n", name);
                return Err(EINVAL);
            };
            // Finish allocating all three requests before the first transfer.
            *packet = Self::property_message(*property, data)?;
        }
        Arc::pin_init(
            pin_init!(Self {
                dev: dev.into(),
                aop,
                service,
                packets,
                protocol,
                rate_hz: Atomic::new(protocol.default_hz),
                batch: Atomic::new(1),
                starts: Atomic::new(0),
                stream <- new_mutex!(Stream::new()),
                idle_work <- new_delayed_work!("Control::idle_work"),
            }),
            GFP_KERNEL,
        )
    }

    fn property_message(prop: u32, value: &[u8]) -> Result<KVec<u8>> {
        let mut msg = KVec::with_capacity(8 + value.len(), GFP_KERNEL)?;
        msg.extend_from_slice(&0u32.to_le_bytes(), GFP_KERNEL)?;
        msg.extend_from_slice(&prop.to_le_bytes(), GFP_KERNEL)?;
        msg.extend_from_slice(value, GFP_KERNEL)?;
        Ok(msg)
    }

    /// Writes a property and returns the firmware's status.
    fn write(&self, prop: u32, value: &[u8]) -> Result<u32> {
        let msg = Self::property_message(prop, value)?;
        self.aop
            .epic_call(&self.service, SUBTYPE_SET_PROPERTY, &msg)
    }

    /// Direct reads back off after a failed start, so they log this at most
    /// once per `DIRECT_IDLE_MS`.
    fn refused(&self, prop: u32, status: u32) -> Error {
        dev_err!(
            self.dev,
            "property {} refused: status {:#x}\n",
            prop,
            status
        );
        EIO
    }

    fn set(&self, prop: u32, value: &[u8]) -> Result {
        match self.write(prop, value)? {
            0 => Ok(()),
            status => Err(self.refused(prop, status)),
        }
    }

    /// A rebind or a PM notification can forget the local flag while the
    /// firmware still holds calibration. Consult the controller first.
    fn calibrate(&self) -> Result {
        self.aop
            .calibrate_motion(&self.service, &mut || self.write_calibration())
    }

    fn write_calibration(&self) -> Result {
        let mut held = 0;
        for ((prop, _), packet) in CALIBRATION.iter().zip(self.packets.iter()) {
            let status = self
                .aop
                .epic_call(&self.service, SUBTYPE_SET_PROPERTY, packet)?;
            match cal_status(status) {
                CalStatus::Taken => {}
                CalStatus::Held => held += 1,
                CalStatus::Refused => return Err(self.refused(*prop, status)),
            }
        }
        if held > 0 {
            dev_dbg!(
                self.dev,
                "{} of {} calibration packets kept from an earlier start\n",
                held,
                CALIBRATION.len()
            );
        }
        Ok(())
    }

    /// The companion properties this service takes around the interval.
    fn companions<'a>(&self, writes: &'a [Write]) -> &'a [Write] {
        if self.protocol.companions {
            writes
        } else {
            &[]
        }
    }

    /// Starts the reports. A refused companion property leaves the service
    /// silent, so it fails the start like a refused interval; a failed start
    /// is undone (see start_or_undo()).
    fn start_reports(&self, batch: u32) -> Result {
        self.starts.fetch_add(1, Relaxed);
        let hz = self.rate_hz.load(Relaxed);
        let companions = [
            (PROP_MODE, MODE_ON),
            (PROP_BATCH, batch_us(batch, hz)),
            (PROP_RAW, 0),
        ];
        start_or_undo(
            self.companions(&companions),
            (PROP_INTERVAL, interval_us(hz)),
            |(prop, value)| self.set(prop, &value.to_le_bytes()),
            || self.undo_start(),
        )
    }

    /// How many reports the firmware gathers for the users there are now.
    fn gathered(&self) -> u32 {
        self.stream.lock().batch(self.batch.load(Relaxed))
    }

    fn stop_reports(&self) -> Result {
        self.stop_companions();
        self.set(PROP_INTERVAL, &0u32.to_le_bytes())
    }

    /// Stops the reports after a failed start, best effort: the start's
    /// error is the one returned.
    fn undo_start(&self) {
        self.stop_companions();
        self.set_logged(PROP_INTERVAL, 0);
    }

    fn stop_companions(&self) {
        for &(prop, value) in self.companions(&STOP_COMPANIONS) {
            self.set_logged(prop, value);
        }
    }

    /// Writes a property on the way to a stop. Its status is only logged: a
    /// stop's zero interval, or a failed start's error, decides.
    fn set_logged(&self, prop: u32, value: u32) {
        match self.write(prop, &value.to_le_bytes()) {
            Ok(0) => {}
            Ok(status) => dev_dbg!(
                self.dev,
                "property {:#x} = {}: status {:#x}\n",
                prop,
                value,
                status
            ),
            Err(e) => dev_dbg!(self.dev, "property {:#x} = {}: {:?}\n", prop, value, e),
        }
    }

    /// Checks once at probe that the service accepts the calibration and the
    /// report interval, then leaves the reports off until someone reads them.
    fn probe_init(&self) -> Result {
        let mut s = self.stream.lock();
        self.calibrate()?;
        s.calibrated = true;
        self.start_reports(1)?;
        self.stop_reports()
    }

    /// Starts or stops the reports to match their users. The caller holds the
    /// stream lock.
    fn sync_locked(&self, s: &mut Stream<Instant<Monotonic>>) -> Result {
        match s.next_action() {
            SyncAction::Start { calibrate } => {
                if calibrate {
                    self.calibrate()?;
                    s.calibrated = true;
                }
                self.start_reports(s.batch(self.batch.load(Relaxed)))?;
                s.active = true;
                Ok(())
            }
            SyncAction::Stop => {
                self.stop_reports()?;
                s.active = false;
                Ok(())
            }
            SyncAction::None => Ok(()),
        }
    }

    /// Sets the rate of the reports. A buffer keeps the rate it was enabled with; reports that
    /// run for direct reads start again at the new one.
    fn set_rate(&self, hz: i32) -> Result {
        if !self.protocol.rates_hz.contains(&hz) {
            return Err(EINVAL);
        }
        let mut s = self.stream.lock();
        if s.buffer_on {
            return Err(EBUSY);
        }
        if self.rate_hz.load(Relaxed) == hz {
            return Ok(());
        }
        if !s.active {
            self.rate_hz.store(hz, Relaxed);
            return Ok(());
        }
        // Until they stop, the reports come at the old rate.
        self.stop_reports()?;
        s.active = false;
        self.rate_hz.store(hz, Relaxed);
        self.sync_locked(&mut s)
    }

    fn schedule_idle(self: &Arc<Self>, delay_ms: u32) {
        let _ =
            workqueue::system_dfl().enqueue_delayed(self.clone(), time::msecs_to_jiffies(delay_ms));
    }

    fn stop_idle_sync(self: &Arc<Self>, disable: bool) {
        // SAFETY: `idle_work` is initialized and pinned in this `Arc`. Both
        // helpers cancel pending work and join a running callback; the disable
        // variant also prevents any later requeue.
        let cancelled = unsafe {
            let work = Work::raw_get(DelayedWork::raw_as_work(ptr::addr_of!(self.idle_work)));
            let delayed = kernel::container_of!(work, bindings::delayed_work, work);
            if disable {
                bindings::disable_delayed_work_sync(delayed)
            } else {
                bindings::cancel_delayed_work_sync(delayed)
            }
        };
        if cancelled {
            // SAFETY: A cancelled pending callback owned exactly one `Arc`
            // transferred by `enqueue_delayed`.
            drop(unsafe { Arc::from_raw(Arc::as_ptr(self)) });
        }
    }

    fn set_buffer(&self, on: bool) -> Result {
        let mut s = self.stream.lock();
        s.buffer_on = on;
        if on {
            s.direct_until = None;
            s.failed_until = None;
        }
        // A fall is over before a batch is full.
        if !on || s.event_on {
            self.batch.store(1, Relaxed);
        }
        // Reports that run for a direct read come one at a time.
        let ret = if on && s.active && self.batch.load(Relaxed) > 1 {
            self.stop_reports().and_then(|()| {
                s.active = false;
                self.sync_locked(&mut s)
            })
        } else {
            self.sync_locked(&mut s)
        };
        if on && ret.is_err() {
            // The IIO core does not call predisable after a failed enable.
            s.buffer_on = false;
            self.batch.store(1, Relaxed);
        }
        ret
    }

    fn set_parked(self: &Arc<Self>, parked: bool, reset_cal: bool) -> Result {
        let ret = {
            let mut s = self.stream.lock();
            s.parked = parked;
            s.failed_until = None;
            if parked {
                s.direct_until = None;
            } else if reset_cal {
                s.calibrated = false;
                s.active = false;
            }
            self.sync_locked(&mut s)
        };
        if parked {
            self.stop_idle_sync(false);
        }
        ret
    }

    fn shutdown(self: &Arc<Self>) -> Result {
        let ret = {
            let mut s = self.stream.lock();
            s.parked = true;
            s.direct_until = None;
            s.failed_until = None;
            self.sync_locked(&mut s)
        };
        self.stop_idle_sync(true);
        ret
    }
}

impl WorkItem for Control {
    type Pointer = Arc<Control>;

    fn run(this: Arc<Control>) {
        let mut s = this.stream.lock();
        let Some(deadline) = s.direct_until else {
            return;
        };
        let remaining_ms = (deadline - Instant::<Monotonic>::now()).as_millis_ceil();
        match s.check_idle(remaining_ms) {
            IdleStep::Ignore => {}
            IdleStep::RearmMs(delay_ms) => this.schedule_idle(delay_ms),
            IdleStep::Expire => {
                if let Err(e) = this.sync_locked(&mut s) {
                    dev_warn!(this.dev, "reports not stopped after idle: {:?}\n", e);
                }
            }
        }
    }
}

/// The latest sample, read by the IIO callbacks.
#[derive(Clone, Copy, Default)]
struct Sample {
    xyz: [i32; 3],
    valid: bool,
}

/// Watches the samples for a free fall, in which the sensor shows next to
/// nothing on all three axes instead of 1 g.
#[derive(Clone, Copy)]
struct FreeFall {
    on: bool,
    /// The samples of a fall are shorter than this, in raw counts.
    limit: i32,
    /// For how long they have to be, in microseconds.
    period_us: u32,
    /// How many were in a row up to now.
    below: u32,
    /// The rate and the start of the reports these came with.
    source: (i32, u32),
}

impl FreeFall {
    const fn new() -> Self {
        Self {
            on: false,
            limit: FALL_LIMIT,
            period_us: FALL_PERIOD_US,
            below: 0,
            source: (0, 0),
        }
    }

    fn switch(&mut self, on: bool) {
        self.on = on;
        self.below = 0;
    }

    /// Takes a sample. True for the one that completes a fall, so once in
    /// each: the next needs a sample at or above the limit in between. After
    /// another rate or a new start, as after a sleep, the count begins again.
    fn feed(&mut self, xyz: [i32; 3], hz: i32, start: u32) -> bool {
        if self.source != (hz, start) {
            self.source = (hz, start);
            self.below = 0;
        }
        let square = |v: i32| u64::from(v.unsigned_abs()).pow(2);
        if !self.on || xyz.into_iter().map(square).sum::<u64>() >= square(self.limit) {
            self.below = 0;
            return false;
        }
        self.below = self.below.saturating_add(1);
        // The first sample below the limit starts the period.
        self.below == self.period_us.div_ceil(interval_us(hz)) + 1
    }
}

/// One buffer scan: X, Y and Z, then the timestamp at the next 8-byte
/// boundary, where the IIO core expects it.
#[repr(C, align(8))]
struct Scan {
    xyz: [i32; 3],
    pad: u32,
    timestamp: i64,
}

/// The state shared by the report listener and the IIO device.
#[pin_data]
struct State {
    kind: &'static Kind,
    /// The IIO device, which outlives the report listener.
    iio: IioPtr,
    control: Arc<Control>,
    #[pin]
    sample: SpinLock<Sample>,
    #[pin]
    fall: SpinLock<FreeFall>,
}

impl State {
    /// Returns the latest sample. Without a buffer the reports are started on
    /// demand and kept running until direct reads go quiet for
    /// `DIRECT_IDLE_MS`. A failed start is not tried again for as long; reads
    /// in between return its error.
    fn read_now(&self) -> Result<[i32; 3]> {
        let mut s = self.control.stream.lock();
        if s.parked {
            return Err(EBUSY);
        }
        if let Some((until, _)) = s.failed_until {
            let remaining_ms = (until - Instant::<Monotonic>::now()).as_millis_ceil();
            if let Some(e) = s.check_backoff(remaining_ms) {
                return Err(e);
            }
        }
        let started = !s.active;
        if started {
            // A sample from an earlier start may be stale.
            self.sample.lock().valid = false;
        }
        if !s.buffer_on {
            s.direct_until = Some(Instant::<Monotonic>::now() + Delta::from_millis(DIRECT_IDLE_MS));
        }
        if let Err(e) = self.control.sync_locked(&mut s) {
            s.direct_until = None;
            // Polling readers must not repeat a failing start at their rate.
            let until = Instant::<Monotonic>::now() + Delta::from_millis(DIRECT_IDLE_MS);
            s.failed_until = Some((until, e));
            return Err(e);
        }
        if started {
            let mut waited = 0;
            while waited < FIRST_SAMPLE_MS && !self.sample.lock().valid {
                fsleep(Delta::from_millis(FIRST_SAMPLE_POLL_MS));
                waited += FIRST_SAMPLE_POLL_MS;
            }
            if !s.buffer_on {
                s.direct_until =
                    Some(Instant::<Monotonic>::now() + Delta::from_millis(DIRECT_IDLE_MS));
            }
        }
        if !s.buffer_on {
            self.control.schedule_idle(DIRECT_IDLE_MS as u32);
        }
        let sample = *self.sample.lock();
        if sample.valid {
            Ok(sample.xyz)
        } else {
            Err(ENODATA)
        }
    }
}

struct IioPtr(*mut bindings::iio_dev);

// SAFETY: The IIO device may be used from any thread; the functions this
// driver calls on it from the listener are safe from any context.
unsafe impl Send for IioPtr {}
// SAFETY: See above.
unsafe impl Sync for IioPtr {}

impl State {
    /// The time on the clock the user chose for the device.
    fn now(&self) -> i64 {
        // SAFETY: The listener is removed before the IIO device is freed.
        unsafe { bindings::iio_get_time_ns(self.iio.0) }
    }

    /// The time on that clock when the AOP's clock showed `then_us`, or now if that is no time
    /// of it. An interrupt between reading the two clocks would add its length to the result,
    /// so they are read again when that took long.
    fn time_of(&self, then_us: u64) -> i64 {
        let mut now = self.now();
        for _ in 0..CLOCK_TRIES {
            let Some(before) = aop::age_ns(then_us) else {
                return now;
            };
            now = self.now();
            let after = aop::age_ns(then_us).unwrap_or(before);
            now -= after;
            if after - before <= CLOCK_GAP_NS {
                break;
            }
        }
        now
    }

    /// Takes the sample of a report, taken at `timestamp`.
    fn push(&self, data: &[u8], timestamp: i64) -> Result<()> {
        let xyz = decode(data).ok_or(EMSGSIZE)?;
        *self.sample.lock() = Sample { xyz, valid: true };
        let scan = Scan {
            xyz,
            pad: 0,
            timestamp,
        };
        // SAFETY: As above; `scan` holds the full scan of all three axes,
        // which is the only scan mask the device offers, followed by the
        // timestamp. The core copies what the enabled buffers take.
        unsafe { bindings::iio_push_to_buffers(self.iio.0, ptr::from_ref(&scan).cast()) };
        let control = &self.control;
        let (hz, start) = (control.rate_hz.load(Relaxed), control.starts.load(Relaxed));
        if self.fall.lock().feed(xyz, hz, start) {
            // SAFETY: As above.
            unsafe { bindings::iio_push_event(self.iio.0, FALL_EVENT, timestamp) };
        }
        Ok(())
    }

    /// Turns the free fall event on or off and with it the reports. A buffer
    /// that gathers its reports keeps them that way, so the event has to wait.
    fn set_event(&self, on: bool) -> Result {
        let mut s = self.control.stream.lock();
        // Reports that should run but don't, after a failed resume or rate change, get another try.
        if s.event_on == on && s.next_action() == SyncAction::None {
            return Ok(());
        }
        if on && s.buffer_on && self.control.batch.load(Relaxed) > 1 {
            return Err(EBUSY);
        }
        if on {
            s.failed_until = None;
        }
        s.event_on = on;
        self.fall.lock().switch(on);
        let ret = self.control.sync_locked(&mut s);
        if on && ret.is_err() {
            s.event_on = false;
            self.fall.lock().switch(false);
        }
        ret
    }
}

impl FakehidListener for State {
    fn process_fakehid_report(&self, data: &[u8]) -> Result<()> {
        self.push(data, self.now())
    }

    /// Stamps the sample with the time it was taken, on the clock the user chose for the
    /// device. The AOP passes a sample on up to 9 ms later, and the report arrives with the
    /// jitter of the interrupt and the worker. Without a packet time it is the arrival time.
    fn process_timed_report(&self, data: &[u8], sampled_us: u64) -> Result<()> {
        let timestamp = if self.kind.protocol.packet_time {
            self.time_of(sampled_us)
        } else {
            self.now()
        };
        self.push(data, timestamp)
    }
}

/// The threaded half of the poll function.
///
/// The trigger never fires, so this never runs; it exists because the IRQ
/// core rejects a oneshot poll function without a threaded handler.
///
/// # Safety
///
/// The IIO core calls it with the device's `iio_poll_func`.
unsafe extern "C" fn motion_trigger_handler(
    _irq: core::ffi::c_int,
    p: *mut core::ffi::c_void,
) -> bindings::irqreturn_t {
    let pf = p.cast::<bindings::iio_poll_func>();
    // SAFETY: `p` is the poll function of a registered device that has a
    // current trigger while its buffer runs.
    unsafe { bindings::iio_trigger_notify_done((*(*pf).indio_dev).trig) };
    bindings::irqreturn::IRQ_HANDLED
}

/// The only scan the device offers: X, Y and Z.
static SCAN_MASKS: [usize; 2] = [0b111, 0];

/// The `read_raw` callback of both devices.
///
/// # Safety
///
/// The IIO core calls it with a device registered by [`MotionIio`], one of its
/// channels and valid result pointers.
unsafe extern "C" fn motion_read_raw(
    indio_dev: *mut bindings::iio_dev,
    chan: *const bindings::iio_chan_spec,
    val: *mut i32,
    val2: *mut i32,
    mask: isize,
) -> i32 {
    // SAFETY: The IIO core calls this with the device `MotionIio::new()`
    // registered, whose private data is the `Arc` stored there.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    // SAFETY: `chan` is one of the registered channels.
    let axis = unsafe { (*chan).address };
    let (int, frac, ret) = if mask == bindings::BINDINGS_IIO_CHAN_INFO_RAW as isize {
        let xyz = match state.read_now() {
            Ok(xyz) => xyz,
            Err(e) => return e.to_errno(),
        };
        let Some(&count) = xyz.get(axis) else {
            return EINVAL.to_errno();
        };
        (count, 0, bindings::IIO_VAL_INT)
    } else if mask == bindings::BINDINGS_IIO_CHAN_INFO_SCALE as isize {
        (0, state.kind.scale_nano, bindings::IIO_VAL_INT_PLUS_NANO)
    } else if mask == bindings::BINDINGS_IIO_CHAN_INFO_SAMP_FREQ as isize {
        (
            state.control.rate_hz.load(Relaxed),
            0,
            bindings::IIO_VAL_INT,
        )
    } else {
        return EINVAL.to_errno();
    };
    // SAFETY: `val` and `val2` point to the caller's result variables.
    unsafe {
        *val = int;
        *val2 = frac;
    }
    ret as i32
}

/// The `read_avail` callback of both devices: the rates of the service's firmware.
///
/// # Safety
///
/// As [`motion_read_raw`]; `vals`, `val_type` and `len` are valid result pointers.
unsafe extern "C" fn motion_read_avail(
    indio_dev: *mut bindings::iio_dev,
    _chan: *const bindings::iio_chan_spec,
    vals: *mut *const i32,
    val_type: *mut i32,
    len: *mut i32,
    mask: isize,
) -> i32 {
    if mask != bindings::BINDINGS_IIO_CHAN_INFO_SAMP_FREQ as isize {
        return EINVAL.to_errno();
    }
    // SAFETY: As in `motion_read_raw()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    let rates = state.kind.protocol.rates_hz;
    // SAFETY: By the caller's contract; the list is static.
    unsafe {
        *vals = rates.as_ptr();
        *val_type = bindings::IIO_VAL_INT as i32;
        *len = rates.len() as i32;
    }
    bindings::iio_available_type_IIO_AVAIL_LIST as i32
}

/// The `write_raw` callback of both devices, which sets the rate.
///
/// # Safety
///
/// As [`motion_read_raw`].
unsafe extern "C" fn motion_write_raw(
    indio_dev: *mut bindings::iio_dev,
    _chan: *const bindings::iio_chan_spec,
    val: c_int,
    val2: c_int,
    mask: isize,
) -> c_int {
    if mask != bindings::BINDINGS_IIO_CHAN_INFO_SAMP_FREQ as isize || val2 != 0 {
        return EINVAL.to_errno();
    }
    // SAFETY: As in `motion_read_raw()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    match state.control.set_rate(val) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// The `read_event_config` callback of the accelerometer: whether the free
/// fall event is on.
///
/// # Safety
///
/// As [`motion_read_raw`].
unsafe extern "C" fn fall_read_config(
    indio_dev: *mut bindings::iio_dev,
    _chan: *const bindings::iio_chan_spec,
    _type: bindings::iio_event_type,
    _dir: bindings::iio_event_direction,
) -> c_int {
    // SAFETY: As in `motion_read_raw()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    let on = state.fall.lock().on;
    on.into()
}

/// The `write_event_config` callback of the accelerometer.
///
/// # Safety
///
/// As [`motion_read_raw`].
unsafe extern "C" fn fall_write_config(
    indio_dev: *mut bindings::iio_dev,
    _chan: *const bindings::iio_chan_spec,
    _type: bindings::iio_event_type,
    _dir: bindings::iio_event_direction,
    on: bool,
) -> c_int {
    // SAFETY: As in `motion_read_raw()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    match state.set_event(on) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// The `read_event_value` callback of the accelerometer: the limit in raw
/// counts and the period in seconds.
///
/// # Safety
///
/// As [`motion_read_raw`].
unsafe extern "C" fn fall_read_value(
    indio_dev: *mut bindings::iio_dev,
    _chan: *const bindings::iio_chan_spec,
    _type: bindings::iio_event_type,
    _dir: bindings::iio_event_direction,
    info: bindings::iio_event_info,
    val: *mut c_int,
    val2: *mut c_int,
) -> c_int {
    // SAFETY: As in `motion_read_raw()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    let fall = *state.fall.lock();
    let (int, frac, ret) = match info {
        bindings::iio_event_info_IIO_EV_INFO_VALUE => (fall.limit, 0, bindings::IIO_VAL_INT),
        bindings::iio_event_info_IIO_EV_INFO_PERIOD => (
            (fall.period_us / 1_000_000) as c_int,
            (fall.period_us % 1_000_000) as c_int,
            bindings::IIO_VAL_INT_PLUS_MICRO,
        ),
        _ => return EINVAL.to_errno(),
    };
    // SAFETY: `val` and `val2` point to the caller's result variables.
    unsafe {
        *val = int;
        *val2 = frac;
    }
    ret as c_int
}

/// The `write_event_value` callback of the accelerometer.
///
/// # Safety
///
/// As [`motion_read_raw`].
unsafe extern "C" fn fall_write_value(
    indio_dev: *mut bindings::iio_dev,
    _chan: *const bindings::iio_chan_spec,
    _type: bindings::iio_event_type,
    _dir: bindings::iio_event_direction,
    info: bindings::iio_event_info,
    val: c_int,
    val2: c_int,
) -> c_int {
    // SAFETY: As in `motion_read_raw()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    let mut fall = state.fall.lock();
    match (info, val, val2) {
        (bindings::iio_event_info_IIO_EV_INFO_VALUE, 1.., 0) => fall.limit = val,
        (bindings::iio_event_info_IIO_EV_INFO_PERIOD, 0..FALL_PERIOD_MAX_S, 0..1_000_000)
        | (bindings::iio_event_info_IIO_EV_INFO_PERIOD, FALL_PERIOD_MAX_S, 0) => {
            fall.period_us = val as u32 * 1_000_000 + val2 as u32;
        }
        _ => return EINVAL.to_errno(),
    }
    fall.below = 0;
    0
}

/// Takes the watermark of a buffer that is about to be enabled: the firmware
/// gathers that many reports, as far as it can, so that the CPU wakes up once
/// for all of them. Their times stay those of the samples.
///
/// # Safety
///
/// The IIO core calls it with a device registered by [`MotionIio`].
unsafe extern "C" fn hwfifo_set_watermark(indio_dev: *mut bindings::iio_dev, val: u32) -> c_int {
    // SAFETY: As in `buffer_postenable()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    state.control.batch.store(val.clamp(1, BATCH_MAX), Relaxed);
    0
}

type ShowFn = unsafe extern "C" fn(
    *mut bindings::device,
    *mut bindings::device_attribute,
    *mut c_char,
) -> isize;

/// A read-only attribute of the buffer.
#[repr(transparent)]
struct FifoAttr(bindings::iio_dev_attr);

// SAFETY: The attributes are constant; the IIO core copies them.
unsafe impl Sync for FifoAttr {}

impl FifoAttr {
    const fn new(name: &'static CStr, show: ShowFn) -> Self {
        Self(bindings::iio_dev_attr {
            dev_attr: bindings::device_attribute {
                attr: bindings::attribute {
                    name: name.as_ptr(),
                    mode: 0o444,
                    // SAFETY: Zeroes are valid for this C structure.
                    ..unsafe { mem::zeroed() }
                },
                __bindgen_anon_1: bindings::device_attribute__bindgen_ty_1 { show: Some(show) },
                // SAFETY: As above.
                ..unsafe { mem::zeroed() }
            },
            // SAFETY: As above.
            ..unsafe { mem::zeroed() }
        })
    }
}

/// The attributes that describe the FIFO, and the end of the list.
struct FifoAttrs([*const bindings::iio_dev_attr; 5]);

// SAFETY: The list and what it points to are constant.
unsafe impl Sync for FifoAttrs {}

static FIFO_WATERMARK: FifoAttr = FifoAttr::new(c"hwfifo_watermark", fifo_watermark_show);
static FIFO_WATERMARK_MIN: FifoAttr = FifoAttr::new(c"hwfifo_watermark_min", fifo_min_show);
static FIFO_WATERMARK_MAX: FifoAttr = FifoAttr::new(c"hwfifo_watermark_max", fifo_max_show);
static FIFO_ENABLED: FifoAttr = FifoAttr::new(c"hwfifo_enabled", fifo_enabled_show);
static FIFO_ATTRS: FifoAttrs = FifoAttrs([
    &raw const FIFO_WATERMARK.0,
    &raw const FIFO_WATERMARK_MIN.0,
    &raw const FIFO_WATERMARK_MAX.0,
    &raw const FIFO_ENABLED.0,
    ptr::null(),
]);

/// Prints `value` into a sysfs page.
///
/// # Safety
///
/// `buf` is the page the driver core passed to a show function.
unsafe fn emit(buf: *mut c_char, value: u32) -> isize {
    // SAFETY: By the caller's contract; the format takes one unsigned int.
    unsafe { bindings::sysfs_emit(buf, c"%u\n".as_char_ptr(), value) as isize }
}

/// How many reports the firmware gathers now.
///
/// # Safety
///
/// `dev` is the device of an IIO device registered by [`MotionIio`].
unsafe fn batch_of(dev: *mut bindings::device) -> u32 {
    // SAFETY: By the caller's contract `dev` is inside an `iio_dev`, whose
    // private data is the `Arc<State>` stored by `MotionIio::new()`.
    let state = unsafe {
        let indio_dev = kernel::container_of!(dev, bindings::iio_dev, dev);
        Arc::<State>::borrow((*indio_dev).priv_.cast())
    };
    state.control.gathered()
}

/// # Safety
///
/// The driver core calls it for the buffer of a device registered by [`MotionIio`].
unsafe extern "C" fn fifo_watermark_show(
    dev: *mut bindings::device,
    _attr: *mut bindings::device_attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: By the caller's contract.
    unsafe { emit(buf, batch_of(dev)) }
}

/// # Safety
///
/// As [`fifo_watermark_show`].
unsafe extern "C" fn fifo_enabled_show(
    dev: *mut bindings::device,
    _attr: *mut bindings::device_attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: By the caller's contract.
    unsafe { emit(buf, (batch_of(dev) > 1).into()) }
}

/// # Safety
///
/// As [`fifo_watermark_show`].
unsafe extern "C" fn fifo_min_show(
    _dev: *mut bindings::device,
    _attr: *mut bindings::device_attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: By the caller's contract.
    unsafe { emit(buf, 1) }
}

/// # Safety
///
/// As [`fifo_watermark_show`].
unsafe extern "C" fn fifo_max_show(
    _dev: *mut bindings::device,
    _attr: *mut bindings::device_attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: By the caller's contract.
    unsafe { emit(buf, BATCH_MAX) }
}

/// Starts the reports for an enabled buffer.
///
/// # Safety
///
/// The IIO core calls it with a device registered by [`MotionIio`].
unsafe extern "C" fn buffer_postenable(indio_dev: *mut bindings::iio_dev) -> c_int {
    // SAFETY: The private data is the `Arc<State>` stored by `MotionIio::new()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    match state.control.set_buffer(true) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// Stops the reports when the buffer is disabled.
///
/// # Safety
///
/// As [`buffer_postenable`].
unsafe extern "C" fn buffer_predisable(indio_dev: *mut bindings::iio_dev) -> c_int {
    // SAFETY: As in `buffer_postenable()`.
    let state = unsafe { Arc::<State>::borrow((*indio_dev).priv_.cast()) };
    match state.control.set_buffer(false) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

static BUFFER_OPS: bindings::iio_buffer_setup_ops = bindings::iio_buffer_setup_ops {
    preenable: None,
    postenable: Some(buffer_postenable),
    predisable: Some(buffer_predisable),
    postdisable: None,
    validate_scan_mask: None,
};

fn axis_channel(chan_type: u32, modifier: u32, index: i32) -> bindings::iio_chan_spec {
    let mut chan = bindings::iio_chan_spec {
        type_: chan_type,
        channel2: modifier as i32,
        address: index as usize,
        scan_index: index,
        __bindgen_anon_1: bindings::iio_chan_spec__bindgen_ty_1 {
            scan_type: bindings::iio_scan_type {
                __bindgen_anon_1: bindings::iio_scan_type__bindgen_ty_1 { sign: b's' },
                realbits: 32,
                storagebits: 32,
                ..Default::default()
            },
        },
        info_mask_separate: 1usize << bindings::BINDINGS_IIO_CHAN_INFO_RAW,
        info_mask_shared_by_type: (1usize << bindings::BINDINGS_IIO_CHAN_INFO_SCALE)
            | (1usize << bindings::BINDINGS_IIO_CHAN_INFO_SAMP_FREQ),
        info_mask_shared_by_type_available: 1usize << bindings::BINDINGS_IIO_CHAN_INFO_SAMP_FREQ,
        ..Default::default()
    };
    chan.set_modified(1);
    chan
}

/// A free fall, as other accelerometers report it: all axes below a limit. The
/// driver compares the length of all three together, which is a little stricter.
const FALL_MODIFIER: u32 = bindings::iio_modifier_IIO_MOD_X_AND_Y_AND_Z;
const FALL_TYPE: bindings::iio_event_type = bindings::iio_event_type_IIO_EV_TYPE_MAG;
const FALL_DIR: bindings::iio_event_direction = bindings::iio_event_direction_IIO_EV_DIR_FALLING;
/// `IIO_MOD_EVENT_CODE()` of it.
const FALL_EVENT: u64 = ((FALL_TYPE as u64) << 56)
    | ((FALL_DIR as u64) << 48)
    | ((FALL_MODIFIER as u64) << 40)
    | ((bindings::BINDINGS_IIO_ACCEL as u64) << 32);

static FALL_SPEC: bindings::iio_event_spec = bindings::iio_event_spec {
    type_: FALL_TYPE,
    dir: FALL_DIR,
    mask_separate: (1usize << bindings::iio_event_info_IIO_EV_INFO_ENABLE)
        | (1usize << bindings::iio_event_info_IIO_EV_INFO_VALUE)
        | (1usize << bindings::iio_event_info_IIO_EV_INFO_PERIOD),
    mask_shared_by_type: 0,
    mask_shared_by_dir: 0,
    mask_shared_by_all: 0,
};

/// The channel that carries the free fall event; it has no value.
fn fall_channel() -> bindings::iio_chan_spec {
    let mut chan = bindings::iio_chan_spec {
        type_: bindings::BINDINGS_IIO_ACCEL,
        channel2: FALL_MODIFIER as i32,
        scan_index: -1,
        event_spec: &FALL_SPEC,
        num_event_specs: 1,
        ..Default::default()
    };
    chan.set_modified(1);
    chan
}

fn timestamp_channel(index: i32) -> bindings::iio_chan_spec {
    bindings::iio_chan_spec {
        type_: bindings::BINDINGS_IIO_TIMESTAMP,
        channel: -1,
        scan_index: index,
        __bindgen_anon_1: bindings::iio_chan_spec__bindgen_ty_1 {
            scan_type: bindings::iio_scan_type {
                __bindgen_anon_1: bindings::iio_scan_type__bindgen_ty_1 { sign: b's' },
                realbits: 64,
                storagebits: 64,
                ..Default::default()
            },
        },
        ..Default::default()
    }
}

struct Spec {
    /// The gyroscope has all but the last one.
    channels: [bindings::iio_chan_spec; 5],
    info: bindings::iio_info,
    _p: PhantomPinned,
}

/// Owns the IIO device and what it points to.
///
/// It is handed to the platform device's resources right after the
/// allocation. Those are released in reverse order, so the IIO device is
/// freed after the trigger and the triggered buffer, whose release still
/// uses it, and after the driver's own data is gone.
struct IioAlloc {
    dev: *mut bindings::iio_dev,
    _spec: Pin<KBox<Spec>>,
}

impl Drop for IioAlloc {
    fn drop(&mut self) {
        // SAFETY: `self.dev` was allocated in `MotionIio::new()` with an
        // `Arc<State>` as its private data. `MotionIio` has unregistered it
        // and the resources registered after this one are released, so
        // nothing uses either after this.
        unsafe {
            drop(Arc::<State>::from_foreign((*self.dev).priv_.cast()));
            bindings::iio_device_free(self.dev);
        }
    }
}

// SAFETY: The IIO device may be freed from any thread, and the channel
// table is only read.
unsafe impl Send for IioAlloc {}

/// The IIO device of a service, with its buffer.
///
/// The device itself belongs to the platform device's resources, which are
/// released after the driver's data; this only takes it out of view again.
struct MotionIio {
    dev: *mut bindings::iio_dev,
    registered: bool,
}

impl MotionIio {
    /// Allocates the device and its buffer; [`MotionIio::register`] makes it
    /// visible.
    fn new(
        dev: &device::Device<Bound>,
        kind: &'static Kind,
        control: Arc<Control>,
    ) -> Result<(Self, Arc<State>)> {
        let spec = KBox::pin(
            Spec {
                channels: [
                    axis_channel(kind.chan_type, bindings::BINDINGS_IIO_MOD_X, 0),
                    axis_channel(kind.chan_type, bindings::BINDINGS_IIO_MOD_Y, 1),
                    axis_channel(kind.chan_type, bindings::BINDINGS_IIO_MOD_Z, 2),
                    timestamp_channel(3),
                    fall_channel(),
                ],
                info: bindings::iio_info {
                    read_raw: Some(motion_read_raw),
                    read_avail: Some(motion_read_avail),
                    write_raw: Some(motion_write_raw),
                    read_event_config: Some(fall_read_config),
                    write_event_config: Some(fall_write_config),
                    read_event_value: Some(fall_read_value),
                    write_event_value: Some(fall_write_value),
                    // Only the M5's firmware takes a batch interval.
                    hwfifo_set_watermark: if kind.protocol.companions {
                        Some(hwfifo_set_watermark)
                    } else {
                        None
                    },
                    // The buffer fills from the AOP's reports, not from a
                    // trigger, so only the device's own trigger fits it.
                    validate_trigger: Some(bindings::iio_validate_own_trigger),
                    ..Default::default()
                },
                _p: PhantomPinned,
            },
            GFP_KERNEL,
        )?;
        // SAFETY: `dev` is a valid device.
        let indio_dev = unsafe { bindings::iio_device_alloc(dev.as_raw(), 0) };
        if indio_dev.is_null() {
            return Err(ENOMEM);
        }
        let state = match Arc::pin_init(
            pin_init!(State {
                kind,
                iio: IioPtr(indio_dev),
                control,
                sample <- new_spinlock!(Sample::default()),
                fall <- new_spinlock!(FreeFall::new()),
            }),
            GFP_KERNEL,
        ) {
            Ok(state) => state,
            Err(e) => {
                // SAFETY: Allocated above and not registered.
                unsafe { bindings::iio_device_free(indio_dev) };
                return Err(e);
            }
        };
        let has_fall = kind.chan_type == bindings::BINDINGS_IIO_ACCEL;
        // SAFETY: `indio_dev` was allocated above and is not registered yet;
        // `spec` is pinned and lives as long as the device.
        unsafe {
            (*indio_dev).priv_ = state.clone().into_foreign().cast();
            (*indio_dev).name = kind.name.as_char_ptr();
            (*indio_dev).channels = spec.channels.as_ptr();
            (*indio_dev).num_channels = spec.channels.len() as i32 - i32::from(!has_fall);
            (*indio_dev).info = &spec.info;
            (*indio_dev).modes = bindings::INDIO_DIRECT_MODE as i32;
            (*indio_dev).available_scan_masks = SCAN_MASKS.as_ptr();
        }
        // From here the device, its private data and `spec` are freed with
        // the resources of `dev`, also if this fails. It has to come before
        // the trigger and the buffer: resources are released in reverse
        // order, and the release of those two uses the IIO device.
        devres::register(
            dev,
            IioAlloc {
                dev: indio_dev,
                _spec: spec,
            },
            GFP_KERNEL,
        )?;
        let this = Self {
            dev: indio_dev,
            registered: false,
        };
        // The buffer fills as the AOP reports, so the trigger never fires.
        // It exists because userspace finds a buffered sensor through its
        // trigger: iio-sensor-proxy looks for "<name>-dev<id>" and does not
        // use a buffer without one.
        // SAFETY: `dev` is valid and `indio_dev` is allocated; the format
        // takes the device name and its id, both valid here.
        let module = kernel::module::this_module::<crate::LocalModule>();
        let trig = unsafe {
            bindings::__devm_iio_trigger_alloc(
                dev.as_raw(),
                module.as_ptr(),
                c"%s-dev%d".as_char_ptr(),
                kind.name.as_char_ptr(),
                bindings::iio_device_id(indio_dev),
            )
        };
        if trig.is_null() {
            return Err(ENOMEM);
        }
        // SAFETY: `trig` was allocated above; it is unregistered with the
        // platform device's resources, before the IIO device is freed. The
        // IIO device holds its own reference to it until then.
        let ret = unsafe { bindings::devm_iio_trigger_register(dev.as_raw(), trig) };
        if ret < 0 {
            return Err(Error::from_errno(ret));
        }
        // SAFETY: `indio_dev` is not registered yet; the reference taken
        // here is dropped when the IIO device is released.
        unsafe { (*indio_dev).trig = bindings::iio_trigger_get(trig) };
        // SAFETY: Both devices are valid. The buffer is released with the
        // platform device's resources, before the IIO device, which that
        // release reads the buffer and the poll function from. The poll
        // function only stamps the time and completes the trigger; the
        // report listener pushes the scans. The setup ops start the reports
        // for the buffer.
        let ret = unsafe {
            bindings::devm_iio_triggered_buffer_setup_ext(
                dev.as_raw(),
                indio_dev,
                Some(bindings::iio_pollfunc_store_time),
                Some(motion_trigger_handler),
                bindings::iio_buffer_direction_IIO_BUFFER_DIRECTION_IN,
                &BUFFER_OPS,
                if kind.protocol.companions {
                    FIFO_ATTRS.0.as_ptr().cast_mut()
                } else {
                    ptr::null_mut()
                },
            )
        };
        if ret < 0 {
            return Err(Error::from_errno(ret));
        }
        Ok((this, state))
    }

    fn register(&mut self) -> Result {
        let module = kernel::module::this_module::<crate::LocalModule>();
        // SAFETY: `self.dev` is a fully set up, unregistered IIO device.
        let ret = unsafe { bindings::__iio_device_register(self.dev, module.as_ptr()) };
        if ret < 0 {
            return Err(Error::from_errno(ret));
        }
        self.registered = true;
        Ok(())
    }
}

impl Drop for MotionIio {
    fn drop(&mut self) {
        if self.registered {
            // SAFETY: `self.dev` was registered by `register()`. It is
            // freed with the platform device's resources, which outlive
            // this.
            unsafe { bindings::iio_device_unregister(self.dev) };
        }
    }
}

// SAFETY: The IIO core serializes registration and removal internally.
unsafe impl Send for MotionIio {}
// SAFETY: See above; `MotionIio` has no methods taking `&self`.
unsafe impl Sync for MotionIio {}

/// Stops the buffer's reports around system sleep, so that the AOP does not
/// wake the application processor 50 times a second, and starts them again
/// after if a buffer still wants them.
#[repr(C)]
struct PmHook {
    /// First, so that the callback finds the hook from it.
    nb: Opaque<bindings::notifier_block>,
    control: Arc<Control>,
    registered: Atomic<bool>,
}

/// The PM notifier callback.
///
/// # Safety
///
/// `nb` is the notifier block of a registered [`PmHook`].
unsafe extern "C" fn pm_event(
    nb: *mut bindings::notifier_block,
    action: usize,
    _data: *mut c_void,
) -> c_int {
    // SAFETY: `nb` is the first field of a registered `PmHook`.
    let hook = unsafe { &*nb.cast::<PmHook>() };
    let ret = match action as u32 {
        bindings::PM_SUSPEND_PREPARE
        | bindings::PM_HIBERNATION_PREPARE
        | bindings::PM_RESTORE_PREPARE => hook.control.set_parked(true, false),
        // A firmware sleep invalidates the local shortcut. The controller
        // still remembers the packets across a retained firmware session.
        bindings::PM_POST_SUSPEND => {
            // SAFETY: Reads the PM core's sleep-transition flag, which stays
            // set until the next suspend entry.
            let fw_sleep = unsafe { bindings::pm_suspend_via_firmware() };
            hook.control.set_parked(false, fw_sleep)
        }
        bindings::PM_POST_HIBERNATION | bindings::PM_POST_RESTORE => {
            hook.control.set_parked(false, true)
        }
        _ => return bindings::NOTIFY_DONE as c_int,
    };
    if let Err(e) = ret {
        dev_warn!(
            hook.control.dev,
            "reports not switched for sleep: {:?}\n",
            e
        );
    }
    bindings::NOTIFY_OK as c_int
}

/// # Safety
///
/// `nb` stays valid and pinned until [`pm_unregister`] is called on it.
#[cfg(CONFIG_PM_SLEEP)]
unsafe fn pm_register(nb: *mut bindings::notifier_block) -> c_int {
    // SAFETY: By the caller's contract.
    unsafe { bindings::register_pm_notifier(nb) }
}

/// # Safety
///
/// `nb` was registered by [`pm_register`].
#[cfg(CONFIG_PM_SLEEP)]
unsafe fn pm_unregister(nb: *mut bindings::notifier_block) {
    // SAFETY: By the caller's contract.
    unsafe { bindings::unregister_pm_notifier(nb) };
}

/// Without system sleep there is nothing to switch.
///
/// # Safety
///
/// None; the signature matches the one with system sleep.
#[cfg(not(CONFIG_PM_SLEEP))]
unsafe fn pm_register(_nb: *mut bindings::notifier_block) -> c_int {
    0
}

/// # Safety
///
/// None; the signature matches the one with system sleep.
#[cfg(not(CONFIG_PM_SLEEP))]
unsafe fn pm_unregister(_nb: *mut bindings::notifier_block) {}

// SAFETY: The notifier block is only touched by the PM core, which
// serializes registration, removal and the callbacks itself.
unsafe impl Send for PmHook {}
// SAFETY: See above; the other fields are `Sync`.
unsafe impl Sync for PmHook {}

impl PmHook {
    fn new(control: Arc<Control>) -> Result<Pin<KBox<Self>>> {
        let hook = KBox::pin(
            Self {
                nb: Opaque::new(bindings::notifier_block {
                    notifier_call: Some(pm_event),
                    next: ptr::null_mut(),
                    priority: 0,
                }),
                control,
                registered: Atomic::new(false),
            },
            GFP_KERNEL,
        )?;
        // SAFETY: The block is pinned inside the hook, which unregisters it
        // before it goes.
        let ret = unsafe { pm_register(hook.nb.get()) };
        if ret < 0 {
            return Err(Error::from_errno(ret));
        }
        hook.registered.store(true, Relaxed);
        Ok(hook)
    }

    /// Returns once no callback is running any more; repeated calls do
    /// nothing.
    fn unregister(&self) {
        if self.registered.xchg(false, Relaxed) {
            // SAFETY: `nb` was registered by `new()`.
            unsafe { pm_unregister(self.nb.get()) };
        }
    }
}

impl Drop for PmHook {
    fn drop(&mut self) {
        self.unregister();
    }
}

struct IIOAopMotionDriver {
    /// Fields are declared in teardown order: sleep handling first, then the
    /// subscription, which ends before the IIO device goes.
    pm: Pin<KBox<PmHook>>,
    listener: FakehidRegistration,
    control: Arc<Control>,
    _iio: MotionIio,
}

kernel::of_device_table!(
    OF_TABLE,
    &'static Kind,
    [
        (
            of::DeviceId::new(c_str!("apple,t6050-aop-accel")),
            &ACCEL_T8142
        ),
        (
            of::DeviceId::new(c_str!("apple,t6050-aop-gyro")),
            &GYRO_T8142
        ),
        (
            of::DeviceId::new(c_str!("apple,t8142-aop-accel")),
            &ACCEL_T8142
        ),
        (
            of::DeviceId::new(c_str!("apple,t8142-aop-gyro")),
            &GYRO_T8142
        ),
        (of::DeviceId::new(c_str!("apple,aop-accel")), &ACCEL),
        (of::DeviceId::new(c_str!("apple,aop-gyro")), &GYRO),
    ]
);

impl platform::Driver for IIOAopMotionDriver {
    type IdInfo = &'static Kind;
    type Data<'bound> = IIOAopMotionDriver;

    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    fn probe<'bound>(
        pdev: &'bound platform::Device<Core<'_>>,
        info: Option<&'bound Self::IdInfo>,
    ) -> impl PinInit<Self::Data<'bound>, Error> + 'bound {
        let kind = *info.ok_or(ENODEV)?;
        let dev = pdev.as_ref();
        // SAFETY: This driver binds only to the service devices the AOP core
        // registers, and `pdev` is being probed.
        let aop = unsafe { <dyn AOP>::from_child(dev) }?;
        // SAFETY: `dev` is a valid device; the AOP core attached its service
        // record as the platform data of every service device it registers.
        let service = unsafe { (*dev.as_raw()).platform_data.cast::<EPICService>() };
        if service.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: The record lives as long as the device it is attached to.
        let service = unsafe { *service };

        let control = Control::new(dev, aop.clone(), service, kind.protocol)?;
        let (mut iio, state) = MotionIio::new(dev, kind, control.clone())?;
        let listener = FakehidRegistration::new(aop, service, state)?;
        let pm = PmHook::new(control.clone())?;
        // Check once that the service takes the calibration and the interval,
        // then leave the reports off until someone reads them.
        control.probe_init()?;
        if let Err(e) = iio.register() {
            pm.unregister();
            let _ = control.shutdown();
            return Err(e);
        }
        Ok(IIOAopMotionDriver {
            pm,
            listener,
            control,
            _iio: iio,
        })
    }

    fn unbind(_dev: &platform::Device<Core<'_>>, this: Pin<&Self>) {
        this.pm.unregister();
        let _ = this.control.shutdown();
        this.listener.unregister();
    }
}

module_platform_driver! {
    type: IIOAopMotionDriver,
    name: "iio_aop_motion",
    description: "AOP accelerometer and gyroscope driver",
    license: "Dual MIT/GPL",
    alias: ["platform:iio_aop_motion"],
}

#[kunit_tests(iio_aop_motion)]
mod tests {
    use super::*;
    use kernel::{
        faux,
        soc::apple::aop::{ReportListener, SourceRing},
    };

    /// Stands in for the AOP core. The private data of the IIO device holds
    /// the last reference to it once the test has dropped its own, so it
    /// goes when that private data is freed, and notes that in `gone`.
    struct FakeAop {
        gone: Arc<Atomic<bool>>,
        /// The batch interval last written.
        batch_us: Arc<Atomic<u32>>,
        /// Starts and stops are refused.
        refuse: Arc<Atomic<bool>>,
    }

    impl Drop for FakeAop {
        fn drop(&mut self) {
            self.gone.store(true, Relaxed);
        }
    }

    impl AOP for FakeAop {
        fn calibrate_motion(
            &self,
            _svc: &EPICService,
            write: &mut dyn FnMut() -> Result,
        ) -> Result {
            write()
        }
        fn epic_call(&self, _svc: &EPICService, _subtype: u16, msg: &[u8]) -> Result<u32> {
            match (le_u32(msg, 4), le_u32(msg, 8)) {
                (Some(PROP_BATCH), Some(v)) => self.batch_us.store(v, Relaxed),
                (Some(PROP_INTERVAL), Some(_)) if self.refuse.load(Relaxed) => return Ok(1),
                _ => {}
            }
            Ok(0)
        }
        fn epic_call_ret(
            &self,
            _svc: &EPICService,
            _subtype: u16,
            _msg: &[u8],
            _ret_len: usize,
        ) -> Result<(u32, KVec<u8>)> {
            Err(ENODEV)
        }
        fn add_fakehid_listener(
            &self,
            _svc: EPICService,
            _listener: Arc<dyn FakehidListener>,
        ) -> Result<()> {
            Err(ENODEV)
        }
        fn remove_fakehid_listener(&self, _svc: &EPICService) -> bool {
            false
        }
        fn add_report_listener(
            &self,
            _svc: EPICService,
            _subtype: u16,
            _listener: Arc<dyn ReportListener>,
        ) -> Result<()> {
            Err(ENODEV)
        }
        fn remove_report_listener(&self, _svc: &EPICService, _subtype: u16) -> bool {
            false
        }
        fn source_ring(
            &self,
            _dev: &device::Device<Bound>,
            _size: usize,
        ) -> Result<Arc<SourceRing>> {
            Err(ENODEV)
        }
        fn bound_ring(
            &self,
            _dev: &device::Device<Bound>,
            _size: usize,
            _bind: &mut dyn FnMut(u64, u64) -> Result<()>,
        ) -> Result<Arc<SourceRing>> {
            Err(ENODEV)
        }
        fn remove(&self) {}
    }

    /// The default rate is one of the rates on offer, and every rate has the interval that the
    /// firmware was seen to take for it.
    #[test]
    fn rates() {
        for protocol in [&PROTOCOL_V1, &PROTOCOL_T8142] {
            assert!(protocol.rates_hz.contains(&protocol.default_hz));
        }
        assert_eq!(interval_us(PROTOCOL_V1.default_hz), 20_000);
        assert_eq!(interval_us(PROTOCOL_T8142.default_hz), 10_000);
        assert_eq!(interval_us(200), 5_000);
        assert_eq!(interval_us(400), 2_500);
        assert_eq!(interval_us(800), 1_250);
    }

    /// One report at a time is macOS's value; more take as long as their samples.
    #[test]
    fn batches() {
        assert_eq!(batch_us(0, 100), 1);
        assert_eq!(batch_us(1, 100), 1);
        assert_eq!(batch_us(2, 100), 20_000);
        assert_eq!(batch_us(BATCH_MAX, 100), 250_000);
        assert_eq!(batch_us(BATCH_MAX, 800), 31_250);
    }

    /// Feeds `n` samples and returns after which one of them the event came.
    fn feed(fall: &mut FreeFall, n: u32, xyz: [i32; 3], hz: i32) -> KVec<u32> {
        let mut events = KVec::new();
        for i in 1..=n {
            if fall.feed(xyz, hz, 0) {
                let _ = events.push(i, GFP_KERNEL);
            }
        }
        events
    }

    /// A fall is told once, after the period, at every rate; a shorter one and a Mac at rest
    /// are not, and neither is a fall while the event is off.
    #[test]
    fn free_fall() {
        let rest = [0, 0, -65_536];
        let falls = [700, -900, 1_200];
        let mut fall = FreeFall::new();
        assert!(feed(&mut fall, 100, falls, 100).is_empty());

        fall.on = true;
        for (hz, at) in [(50, 5), (100, 9), (200, 17), (400, 33), (800, 65)] {
            assert!(feed(&mut fall, 1_000, rest, hz).is_empty());
            assert!(feed(&mut fall, at - 1, falls, hz).is_empty());
            assert!(feed(&mut fall, 1, rest, hz).is_empty());
            assert_eq!(&feed(&mut fall, 1_000, falls, hz)[..], &[at]);
        }
    }

    /// The limit is on the length of all three axes together and belongs to the rest; the
    /// largest values don't overflow.
    #[test]
    fn free_fall_limit() {
        let mut fall = FreeFall {
            on: true,
            period_us: 0,
            limit: 5_000,
            below: 0,
            source: (100, 0),
        };
        assert!(!fall.feed([3_000, -4_000, 0], 100, 0));
        assert!(!fall.feed([0, 3_000, 4_001], 100, 0));
        assert!(fall.feed([-3_000, 0, 3_999], 100, 0));
        assert!(!fall.feed([i32::MIN; 3], 100, 0));
        fall.limit = i32::MAX;
        assert!(!fall.feed([i32::MIN; 3], 100, 0));
        assert!(fall.feed([i32::MAX - 1, 0, 0], 100, 0));
    }

    /// The event keeps the reports running by itself, but not through sleep.
    #[test]
    fn event_wants_reports() {
        let mut s = Stream::<()>::new();
        s.event_on = true;
        assert_eq!(s.next_action(), SyncAction::Start { calibrate: true });
        s.active = true;
        s.parked = true;
        assert_eq!(s.next_action(), SyncAction::Stop);
        s.parked = false;
        s.buffer_on = true;
        s.event_on = false;
        assert_eq!(s.next_action(), SyncAction::None);
        s.buffer_on = false;
        assert_eq!(s.next_action(), SyncAction::Stop);
    }

    /// A device resource registered after the IIO device is set up, so that
    /// it is released first: it notes whether the IIO device's private data
    /// was already freed when the release of the resources began.
    struct ReleaseStart {
        gone: Arc<Atomic<bool>>,
        ran: Arc<Atomic<bool>>,
        gone_before: Arc<Atomic<bool>>,
    }

    impl Drop for ReleaseStart {
        fn drop(&mut self) {
            self.gone_before.store(self.gone.load(Relaxed), Relaxed);
            self.ran.store(true, Relaxed);
        }
    }

    /// The IIO device and its private data stay until the resources of the
    /// parent device, among them the triggered buffer and the trigger, are
    /// released; dropping `MotionIio`, as a failed probe and an unbind do
    /// before that release, does not free them.
    #[test]
    fn iio_device_is_freed_with_the_device_resources() -> Result {
        let gone = Arc::new(Atomic::new(false), GFP_KERNEL)?;
        let ran = Arc::new(Atomic::new(false), GFP_KERNEL)?;
        let gone_before = Arc::new(Atomic::new(false), GFP_KERNEL)?;

        let reg = faux::Registration::new(c"iio-aop-motion-kunit", None)?;
        let fdev: &faux::Device<Bound> = reg.as_ref();
        let dev: &device::Device<Bound> = fdev.as_ref();
        let plain: &device::Device = dev;
        let aop: Arc<dyn AOP> = Arc::new(
            FakeAop {
                gone: gone.clone(),
                batch_us: Arc::new(Atomic::new(0), GFP_KERNEL)?,
                refuse: Arc::new(Atomic::new(false), GFP_KERNEL)?,
            },
            GFP_KERNEL,
        )?;
        let control = Arc::pin_init(
            pin_init!(Control {
                dev: plain.into(),
                aop,
                service: EPICService {
                    channel: 0,
                    endpoint: 0,
                },
                packets: [KVec::new(), KVec::new(), KVec::new()],
                protocol: ACCEL.protocol,
                rate_hz: Atomic::new(ACCEL.protocol.default_hz),
                batch: Atomic::new(1),
                starts: Atomic::new(0),
                stream <- new_mutex!(Stream::new()),
                idle_work <- new_delayed_work!("Control::idle_work"),
            }),
            GFP_KERNEL,
        )?;
        let (iio, state) = MotionIio::new(dev, &ACCEL, control.clone())?;
        // The test's own reference keeps the memory of the IIO device valid
        // whoever drops the allocation's reference, and whenever.
        let indio_dev = iio.dev;
        // SAFETY: `indio_dev` was just allocated and is live.
        unsafe { bindings::get_device(&raw mut (*indio_dev).dev) };
        let started = devres::register(
            dev,
            ReleaseStart {
                gone: gone.clone(),
                ran: ran.clone(),
                gone_before: gone_before.clone(),
            },
            GFP_KERNEL,
        );

        drop(state);
        drop(control);
        drop(iio);
        let gone_after_drop = gone.load(Relaxed);
        // Unbinds the device, which releases its resources.
        drop(reg);
        let gone_after_release = gone.load(Relaxed);
        // SAFETY: Drops the reference taken above.
        unsafe { bindings::put_device(&raw mut (*indio_dev).dev) };

        started?;
        assert!(!gone_after_drop);
        assert!(ran.load(Relaxed));
        assert!(!gone_before.load(Relaxed));
        assert!(gone_after_release);
        Ok(())
    }

    /// Runs `check` with an M5 accelerometer on a fake AOP.
    fn with_accel(
        name: &CStr,
        check: impl FnOnce(&State, &Atomic<u32>, &Atomic<bool>) -> Result,
    ) -> Result {
        let batch_us = Arc::new(Atomic::new(0), GFP_KERNEL)?;
        let refuse = Arc::new(Atomic::new(false), GFP_KERNEL)?;
        let reg = faux::Registration::new(name, None)?;
        let fdev: &faux::Device<Bound> = reg.as_ref();
        let dev: &device::Device<Bound> = fdev.as_ref();
        let plain: &device::Device = dev;
        let aop: Arc<dyn AOP> = Arc::new(
            FakeAop {
                gone: Arc::new(Atomic::new(false), GFP_KERNEL)?,
                batch_us: batch_us.clone(),
                refuse: refuse.clone(),
            },
            GFP_KERNEL,
        )?;
        let control = Arc::pin_init(
            pin_init!(Control {
                dev: plain.into(),
                aop,
                service: EPICService {
                    channel: 0,
                    endpoint: 0,
                },
                packets: [KVec::new(), KVec::new(), KVec::new()],
                protocol: ACCEL_T8142.protocol,
                rate_hz: Atomic::new(ACCEL_T8142.protocol.default_hz),
                batch: Atomic::new(1),
                starts: Atomic::new(0),
                stream <- new_mutex!(Stream::new()),
                idle_work <- new_delayed_work!("Control::idle_work"),
            }),
            GFP_KERNEL,
        )?;
        let (iio, state) = MotionIio::new(dev, &ACCEL_T8142, control)?;
        let ret = check(&state, &batch_us, &refuse);
        drop(iio);
        ret
    }

    /// Another rate and a new start of the reports begin the count again, and the fall is told.
    #[test]
    fn free_fall_counts_one_start() {
        let falls = [0; 3];
        let mut fall = FreeFall::new();
        fall.switch(true);
        // 80 ms are 65 samples at 800 Hz and 9 at 100 Hz.
        for _ in 0..60 {
            assert!(!fall.feed(falls, 800, 1));
        }
        for n in 1..=20 {
            assert_eq!(fall.feed(falls, 100, 1), n == 9);
        }
        fall.switch(true);
        for _ in 0..8 {
            assert!(!fall.feed(falls, 100, 1));
        }
        for n in 1..=20 {
            assert_eq!(fall.feed(falls, 100, 2), n == 9);
        }
    }

    /// The IIO core sets the watermark some time before it enables the buffer. An event that is
    /// switched on in between still gets every report by itself.
    #[test]
    fn event_between_watermark_and_buffer() -> Result {
        with_accel(c"iio-aop-motion-start", |state, batch_us, _| {
            state.control.batch.store(BATCH_MAX, Relaxed);
            state.set_event(true)?;
            assert_eq!(state.control.gathered(), 1);
            state.control.set_buffer(true)?;
            assert_eq!(batch_us.load(Relaxed), super::batch_us(1, 100));
            // The rate starts them again.
            state.control.set_buffer(false)?;
            state.control.batch.store(BATCH_MAX, Relaxed);
            state.control.set_rate(200)?;
            assert_eq!(batch_us.load(Relaxed), super::batch_us(1, 200));
            // Without the event the buffer gets its watermark.
            state.set_event(false)?;
            state.control.batch.store(BATCH_MAX, Relaxed);
            state.control.set_buffer(true)?;
            assert_eq!(batch_us.load(Relaxed), super::batch_us(BATCH_MAX, 200));
            assert_eq!(state.control.gathered(), BATCH_MAX);
            Ok(())
        })
    }

    /// A rate that can't be set leaves the old one, at which the reports go on.
    #[test]
    fn failed_stop_keeps_the_rate() -> Result {
        with_accel(c"iio-aop-motion-rate", |state, _, refuse| {
            state.set_event(true)?;
            refuse.store(true, Relaxed);
            assert!(state.control.set_rate(200).is_err());
            assert_eq!(state.control.rate_hz.load(Relaxed), 100);
            assert!(state.control.stream.lock().active);
            refuse.store(false, Relaxed);
            state.control.set_rate(200)?;
            assert_eq!(state.control.rate_hz.load(Relaxed), 200);
            Ok(())
        })
    }

    /// Each start of the reports is a new one for the count of a fall.
    #[test]
    fn sleep_and_rate_are_new_starts() -> Result {
        with_accel(c"iio-aop-motion-starts", |state, _, _| {
            state.set_event(true)?;
            let first = state.control.starts.load(Relaxed);
            state.control.set_parked(true, false)?;
            state.control.set_parked(false, false)?;
            assert_eq!(state.control.starts.load(Relaxed), first + 1);
            state.control.set_rate(200)?;
            assert_eq!(state.control.starts.load(Relaxed), first + 2);
            Ok(())
        })
    }

    /// After a failed start at resume, switching the event on again starts the reports or
    /// returns the error.
    #[test]
    fn event_after_a_failed_resume() -> Result {
        with_accel(c"iio-aop-motion-resume", |state, _, refuse| {
            state.set_event(true)?;
            state.control.set_parked(true, false)?;
            refuse.store(true, Relaxed);
            assert!(state.control.set_parked(false, false).is_err());
            assert!(state.set_event(true).is_err());
            refuse.store(false, Relaxed);
            state.set_event(true)?;
            assert!(state.control.stream.lock().active);
            Ok(())
        })
    }
}
