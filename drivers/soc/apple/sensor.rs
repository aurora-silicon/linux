// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! The fingerprint sensor over SPI.

use kernel::prelude::*;
use kernel::sync::atomic::{Atomic, Relaxed};
use kernel::time::delay::fsleep;
use kernel::time::Delta;

extern "C" {
    fn sep_sensor_register() -> c_int;
    fn sep_sensor_unregister();
    fn sep_sensor_bound() -> c_int;
    fn sep_sensor_power_line() -> c_int;
    fn sep_sensor_cs_timing_mode() -> c_int;
    fn sep_sensor_power_cycle() -> c_int;
    fn sep_sensor_power_source() -> c_int;
    fn sep_sensor_power(on: c_int) -> c_int;
    fn sep_sensor_xfer(tx: *const c_void, rx: *mut c_void, len: usize) -> c_int;
    fn sep_sensor_xfer_tx(tx: *const c_void, len: usize) -> c_int;
    fn sep_sensor_xfer2(tx: *const c_void, tx_len: usize, rx: *mut c_void, rx_len: usize) -> c_int;
    fn sep_sensor_irq_setup() -> c_int;
    fn sep_sensor_irq_available() -> c_int;
    fn sep_sensor_irq_arm();
    fn sep_sensor_irq_wait(timeout_ms: c_uint) -> c_int;
    fn sep_sensor_firmware_name(index: c_uint) -> *const c_char;
    fn apple_touchid_busy_begin();
    fn apple_touchid_busy_end();
}

/// Marks the sensor as reading for as long as it lives (see
/// `drivers/soc/apple/touchid_busy.c`): on MacBooks the sensor is the power
/// key, and the SMC input driver ignores a power key press while one of these
/// is alive and for a moment after the last one drops, as macOS does.
pub(crate) struct Reading(());

impl Reading {
    pub(crate) fn begin() -> Reading {
        // SAFETY: no arguments; the counter it bumps lives in built-in code.
        unsafe { apple_touchid_busy_begin() };
        Reading(())
    }
}

impl Drop for Reading {
    fn drop(&mut self) {
        // SAFETY: pairs with the `apple_touchid_busy_begin()` in `begin()`.
        unsafe { apple_touchid_busy_end() };
    }
}

/// The calibration blob's name from the board description, or `None` when the
/// sensor node has no `firmware-name` property (the caller then uses a default).
pub(crate) fn firmware_name() -> Option<&'static CStr> {
    firmware_name_at(0)
}

/// The signed root-key container's name from the board description: the
/// second `firmware-name` entry, or `None` when the board gives only the
/// calibration (the caller then uses a default).
pub(crate) fn root_key_firmware_name() -> Option<&'static CStr> {
    firmware_name_at(1)
}

fn firmware_name_at(index: c_uint) -> Option<&'static CStr> {
    // SAFETY: the shim returns NULL or a pointer to a NUL-terminated string
    // owned by the device property and valid for the device's lifetime.
    let ptr = unsafe { sep_sensor_firmware_name(index) };
    if ptr.is_null() {
        return None;
    }
    // SAFETY: a non-NULL return is a valid NUL-terminated C string.
    Some(unsafe { CStr::from_char_ptr(ptr) })
}

// Spi2.
pub(crate) const CONTROLLER_BASE: u64 = 0x3_9b10_8000;
pub(crate) const CHIP_SELECT: u32 = 0;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum CsTiming {
    Software,
    HookBypassed,
    Hardware,
}

impl CsTiming {
    fn from_wire(v: c_int) -> CsTiming {
        match v {
            2 => CsTiming::Hardware,
            1 => CsTiming::HookBypassed,
            _ => CsTiming::Software,
        }
    }

    pub(crate) fn name(self) -> &'static CStr {
        match self {
            CsTiming::Hardware => c"HARDWARE — programmed into the controller, which is what this sensor needs",
            CsTiming::HookBypassed => {
                c"emulated — the controller has a set_cs_timing hook but a GPIO chip select bypasses it"
            }
            CsTiming::Software => c"emulated in software — no set_cs_timing hook, and the sensor does not accept this",
        }
    }

    pub(crate) fn is_hardware(self) -> bool {
        matches!(self, CsTiming::Hardware)
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum PowerSource {
    None,
    NodeProperty,
    /// Rails switched by the SMC on J700.
    SmcRails,
}

impl PowerSource {
    fn from_wire(v: c_int) -> PowerSource {
        match v {
            1 => PowerSource::NodeProperty,
            3 => PowerSource::SmcRails,
            _ => PowerSource::None,
        }
    }

    pub(crate) fn name(self) -> &'static CStr {
        match self {
            PowerSource::None => c"none — no power line was taken",
            PowerSource::NodeProperty => c"the sensor node's own gpios property",
            PowerSource::SmcRails => c"the sensor node's SMC-switched rails (apple,smc-power-key)",
        }
    }
}

pub(crate) const POWER_ON_READ_DELAYS_MS: [u32; 4] = [0, 3, 10, 50];

pub(crate) const STATUS_IDENTIFIER: usize = 12;
// Known Mesa sensor revisions, including the J700's 0x3356.
pub(crate) const KNOWN_IDENTIFIERS: [u16; 3] = [0x3352, 0x3356, 0x335e];
static_assert!(STATUS_IDENTIFIER + 2 <= STATUS_LEN);

const CMD_LEN: usize = 7;
const CMD_GET_STATUS: [u8; CMD_LEN] = [0x80, 0x10, 0x00, 0x07, 0x00, 0x00, 0x00];
const CMD_IDLE: [u8; CMD_LEN] = [0x80, 0x30, 0x00, 0x07, 0x00, 0x00, 0x00];
const CMD_START_CAPTURE: [u8; CMD_LEN] = [0x80, 0x40, 0x00, 0x07, 0x00, 0x00, 0x00];
// Stops imaging but keeps the finger detector running: the sensor falls to
// idle (state 0) when the finger is lifted. macOS sends it after the frames of
// a touch are taken and arms the next capture when the sensor reports idle.
const CMD_PAUSE_CAPTURE: [u8; CMD_LEN] = [0x80, 0x41, 0x00, 0x07, 0x00, 0x00, 0x00];
// Precedes the patch blob.
const CMD_SETUP_PATCH_ENABLE: [u8; CMD_LEN] = [0x80, 0x60, 0x00, 0x07, 0x00, 0x00, 0x00];
const CMD_GET_SENSOR_SERIAL: [u8; CMD_LEN] = [0x80, 0x70, 0x00, 0x07, 0x00, 0x00, 0x00];
const CMD_GET_NONCE: [u8; CMD_LEN] = [0x80, 0x35, 0x00, 0x07, 0x00, 0x00, 0x00];

const READ_CMD_LEN: usize = 11;
const CMD_READ_PREFIX: [u8; CMD_LEN] = [0x80, 0x13, 0x00, 0x0b, 0x00, 0x00, 0x00];

const STATUS_XFER_LEN: usize = 23;
const STATUS_AT: usize = 7;
pub(crate) const STATUS_LEN: usize = 16;
static_assert!(STATUS_AT + STATUS_LEN == STATUS_XFER_LEN);

// Offsets index the 16-byte status, not the 23-byte transfer.
// Status flags, status[11]. In the macOS trace of the J700 sensor it reads 0x0c
// while armed or idle with no finger, 0x0e once a finger is on and 0x8e with a
// frame ready: bit 1 is the finger detector, bit 7 a frame.
const STATUS_FLAGS: usize = 11;
const FLAG_FINGER: u8 = 0x02;
static_assert!(STATUS_FLAGS < STATUS_LEN);
const STATUS_STATE: usize = STATUS_AT + 7;
const STATUS_COUNT: usize = STATUS_AT + 12;

static_assert!(STATUS_STATE == 14);
static_assert!(STATUS_COUNT == 19);
static_assert!(STATUS_COUNT + 4 == STATUS_XFER_LEN);
static_assert!(STATUS_STATE >= STATUS_AT && STATUS_STATE < STATUS_AT + STATUS_LEN);
static_assert!(STATUS_COUNT >= STATUS_AT && STATUS_COUNT + 4 <= STATUS_AT + STATUS_LEN);

pub(crate) const STATE_DATA_READY: u8 = 7;
// A finger is on the sensor and it is imaging; frames follow as state 7.
pub(crate) const STATE_READING: u8 = 19;
pub(crate) const STATE_IDLE: u8 = 0;
pub(crate) const STATE_ARMED: u8 = 17;
static_assert!(STATE_ARMED != STATE_READING);
static_assert!(STATE_ARMED != STATE_DATA_READY);
static_assert!(STATE_ARMED != STATE_IDLE);
pub(crate) const STATE_NEEDS_PATCH: u8 = 9;

// status[8], not the state byte status[7].
pub(crate) const STATUS_PATCH_ACK: usize = 8;
pub(crate) const PATCH_ACCEPTED: u8 = 0x29;
static_assert!(STATUS_PATCH_ACK != 7);
static_assert!(STATUS_PATCH_ACK < STATUS_LEN);

pub(crate) const MAX_CAPTURE: usize = 0x10000;

const CRC_LEN: usize = 2;

const FRAME_HEADER: usize = 7;
const FRAME_LEN_AT: usize = 3;
static_assert!(FRAME_LEN_AT + 2 <= FRAME_HEADER);

const TYPE_SESSION: u8 = 0x72;
const TYPE_SEQUENCE: u8 = 0x73;
const TYPE_ENCRYPTED: u8 = 0x55;

pub(crate) const SESSION_SHARE_LEN: usize = 40;
pub(crate) const CHALLENGE_LEN: usize = 64;

const MAX_FRAME_PAYLOAD: usize = CHALLENGE_LEN;
static_assert!(SESSION_SHARE_LEN <= MAX_FRAME_PAYLOAD);

pub(crate) const SESSION_REPLY_LEN: usize = 0x33;
pub(crate) const SESSION_REPLY_AT: usize = 9;
pub(crate) const CHALLENGE_REPLY_LEN: usize = 0x4b;
pub(crate) const CHALLENGE_REPLY_AT: usize = 9;

static_assert!(SESSION_REPLY_AT + SESSION_SHARE_LEN <= SESSION_REPLY_LEN);
static_assert!(CHALLENGE_REPLY_AT + CHALLENGE_LEN <= CHALLENGE_REPLY_LEN);

fn check(rc: c_int) -> Result<()> {
    if rc < 0 {
        Err(Error::from_errno(rc))
    } else {
        Ok(())
    }
}

pub(crate) fn register_driver() -> Result<()> {
    // SAFETY: takes no arguments and is idempotent.
    check(unsafe { sep_sensor_register() })
}

pub(crate) fn unregister_driver() {
    // SAFETY: idempotent, and safe when nothing was ever registered.
    unsafe { sep_sensor_unregister() }
}

pub(crate) fn is_bound() -> bool {
    // SAFETY: reads one pointer for nullness.
    unsafe { sep_sensor_bound() != 0 }
}

#[allow(dead_code)]
pub(crate) fn power_line() -> Option<i32> {
    // SAFETY: no arguments; returns a negative errno when unbound.
    let n = unsafe { sep_sensor_power_line() };
    if n < 0 {
        None
    } else {
        Some(n)
    }
}

pub(crate) fn power_cycle() -> bool {
    // SAFETY: the shim holds the descriptor and applies its delays.
    unsafe { sep_sensor_power_cycle() == 0 }
}

pub(crate) fn cs_timing() -> CsTiming {
    // SAFETY: reads one int.
    CsTiming::from_wire(unsafe { sep_sensor_cs_timing_mode() })
}

pub(crate) fn power_source() -> PowerSource {
    // SAFETY: reads one int.
    PowerSource::from_wire(unsafe { sep_sensor_power_source() })
}

pub(crate) fn power(on: bool) -> bool {
    // SAFETY: the shim holds the descriptor and applies its delays.
    unsafe { sep_sensor_power(if on { 1 } else { 0 }) == 0 }
}

/// Sets up the data-ready interrupt once, while the sensor is idle. Returns
/// true when an interrupt is available for interrupt-driven capture.
pub(crate) fn irq_setup() -> bool {
    // SAFETY: no arguments; idempotent, falls back to -errno when unavailable.
    unsafe { sep_sensor_irq_setup() == 0 }
}

pub(crate) fn irq_available() -> bool {
    // SAFETY: reads one int.
    unsafe { sep_sensor_irq_available() != 0 }
}

/// Clears any stale data-ready signal before a capture.
pub(crate) fn irq_arm() {
    // SAFETY: no arguments; a no-op when no IRQ is configured.
    unsafe { sep_sensor_irq_arm() }
}

/// Waits up to `timeout_ms` for the data-ready line to assert. Returns true if
/// it fired, false on timeout or when no interrupt is configured.
pub(crate) fn irq_wait(timeout_ms: c_uint) -> bool {
    // SAFETY: no pointers; the shim owns the completion and the IRQ line.
    unsafe { sep_sensor_irq_wait(timeout_ms) == 0 }
}

fn command(cmd: &[u8; CMD_LEN]) -> Result<()> {
    let mut rx = [0u8; CMD_LEN];
    // SAFETY: both buffers are `CMD_LEN` bytes and live across the call.
    check(unsafe { sep_sensor_xfer(cmd.as_ptr().cast(), rx.as_mut_ptr().cast(), CMD_LEN) })
}

pub(crate) fn idle() -> Result<()> {
    command(&CMD_IDLE)
}

pub(crate) fn start_capture() -> Result<()> {
    command(&CMD_START_CAPTURE)
}

pub(crate) fn pause_capture() -> Result<()> {
    command(&CMD_PAUSE_CAPTURE)
}

pub(crate) fn setup_patch_enable() -> Result<()> {
    command(&CMD_SETUP_PATCH_ENABLE)
}

fn wipe_bytes(bytes: &mut [u8]) {
    for b in bytes.iter_mut() {
        // SAFETY: `b` is a valid, uniquely borrowed byte for this write.
        unsafe { core::ptr::write_volatile(b, 0) };
    }
}

/// Fixed-size stack buffer whose bytes are volatile-zeroed on drop, however
/// the transfer using it ends.
#[repr(transparent)]
struct WipeBuf<const N: usize>([u8; N]);

impl<const N: usize> WipeBuf<N> {
    fn zeroed() -> Self {
        Self([0u8; N])
    }

    fn filled(byte: u8) -> Self {
        Self([byte; N])
    }
}

impl<const N: usize> Drop for WipeBuf<N> {
    fn drop(&mut self) {
        wipe_bytes(&mut self.0);
    }
}

fn send_framed_with(
    frame_type: u8,
    payload: &[u8],
    tx: impl FnOnce(&[u8]) -> Result<()>,
) -> Result<()> {
    let total = FRAME_HEADER + payload.len();
    if payload.len() > MAX_FRAME_PAYLOAD || total > u16::MAX as usize {
        return Err(EINVAL);
    }

    let mut frame = WipeBuf::<{ FRAME_HEADER + MAX_FRAME_PAYLOAD }>::zeroed();
    frame.0[0] = 0x80;
    frame.0[1] = frame_type;
    frame.0[FRAME_LEN_AT..FRAME_LEN_AT + 2].copy_from_slice(&(total as u16).to_le_bytes());
    frame.0[FRAME_HEADER..total].copy_from_slice(payload);

    tx(&frame.0[..total])
}

fn send_framed(frame_type: u8, payload: &[u8]) -> Result<()> {
    send_framed_with(frame_type, payload, |bytes| SensorFrameIo.xfer_tx(bytes))
}

const ENCRYPTED_OVERHEAD: usize = FRAME_HEADER + CRC_LEN;
static_assert!(ENCRYPTED_OVERHEAD == 9);
const ENCRYPTED_TRANSFER_MAX: usize = 0x12b;
static_assert!(ENCRYPTED_TRANSFER_MAX < 0x12c);

pub(crate) struct Geometry {
    declared: usize,
    transfer: usize,
}

impl Geometry {
    // 0x5d.
    pub(crate) const COVERAGE: Geometry = Geometry {
        declared: 0x40,
        transfer: 0x40,
    };
    // 0x5c.
    pub(crate) const OPERATION: Geometry = Geometry {
        declared: 0x40,
        transfer: 0x40,
    };
    pub(crate) const MODULE_CHALLENGE: Geometry = Geometry {
        declared: 0x49,
        transfer: 0x49,
    };

    // 0x6a, transmitted zero-padded past declared.
    pub(crate) const TRANSPARENT: Geometry = Geometry {
        declared: 0x4d,
        transfer: 0x12b,
    };

    pub(crate) const fn payload_capacity(&self) -> usize {
        self.declared - ENCRYPTED_OVERHEAD
    }

    pub(crate) fn declared(&self) -> usize {
        self.declared
    }
}

static_assert!(Geometry::MODULE_CHALLENGE.declared < 0x12c);
static_assert!(Geometry::MODULE_CHALLENGE.declared > ENCRYPTED_OVERHEAD);
static_assert!(Geometry::MODULE_CHALLENGE.transfer >= Geometry::MODULE_CHALLENGE.declared);
static_assert!(Geometry::MODULE_CHALLENGE.transfer <= ENCRYPTED_TRANSFER_MAX);
static_assert!(Geometry::MODULE_CHALLENGE.payload_capacity() == 0x40);
static_assert!(Geometry::COVERAGE.declared < 0x12c);
static_assert!(Geometry::OPERATION.declared < 0x12c);
static_assert!(Geometry::TRANSPARENT.declared < 0x12c);
static_assert!(Geometry::COVERAGE.declared > ENCRYPTED_OVERHEAD);
static_assert!(Geometry::OPERATION.declared > ENCRYPTED_OVERHEAD);
static_assert!(Geometry::TRANSPARENT.declared > ENCRYPTED_OVERHEAD);
static_assert!(Geometry::COVERAGE.transfer >= Geometry::COVERAGE.declared);
static_assert!(Geometry::OPERATION.transfer >= Geometry::OPERATION.declared);
static_assert!(Geometry::TRANSPARENT.transfer >= Geometry::TRANSPARENT.declared);
static_assert!(Geometry::COVERAGE.transfer <= ENCRYPTED_TRANSFER_MAX);
static_assert!(Geometry::OPERATION.transfer <= ENCRYPTED_TRANSFER_MAX);
static_assert!(Geometry::TRANSPARENT.transfer <= ENCRYPTED_TRANSFER_MAX);

fn crc16_ansi(data: &[u8]) -> u16 {
    let mut crc: u16 = 0;
    for &byte in data {
        crc ^= u16::from(byte);
        for _ in 0..8 {
            if crc & 1 != 0 {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    crc
}

pub(crate) struct Params(KVec<u8>);

impl Params {
    pub(crate) fn new(blob: KVec<u8>) -> Params {
        Params(blob)
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.0.is_empty()
    }

    pub(crate) fn len(&self) -> usize {
        self.0.len()
    }
}

impl Drop for Params {
    fn drop(&mut self) {
        wipe_bytes(&mut self.0);
    }
}

pub(crate) enum ParamsError {
    Empty,
    TooLong(usize, usize),
    Transfer(Error),
}

fn validate_params(params: &Params, geom: &Geometry) -> core::result::Result<(), ParamsError> {
    if params.0.is_empty() {
        return Err(ParamsError::Empty);
    }
    let capacity = geom.payload_capacity();
    if params.0.len() > capacity {
        return Err(ParamsError::TooLong(params.0.len(), capacity));
    }
    Ok(())
}

fn send_encrypted_parameters_with(
    params: &Params,
    geom: &Geometry,
    tx: impl FnOnce(&[u8]) -> Result<()>,
) -> core::result::Result<(), ParamsError> {
    validate_params(params, geom)?;

    let declared = geom.declared;
    let transfer = geom.transfer;
    let mut frame = WipeBuf::<ENCRYPTED_TRANSFER_MAX>::zeroed();

    frame.0[0] = 0x80;
    frame.0[1] = TYPE_ENCRYPTED;
    // Declared size, not the transferred count; the tail past it is zero padding.
    frame.0[FRAME_LEN_AT..FRAME_LEN_AT + 2].copy_from_slice(&(declared as u16).to_le_bytes());
    frame.0[FRAME_HEADER..FRAME_HEADER + params.0.len()].copy_from_slice(&params.0);

    let crc_at = declared - CRC_LEN;
    let crc = crc16_ansi(&frame.0[..crc_at]);
    frame.0[crc_at..declared].copy_from_slice(&crc.to_le_bytes());

    tx(&frame.0[..transfer]).map_err(ParamsError::Transfer)
}

pub(crate) fn send_encrypted_parameters(
    params: &Params,
    geom: &Geometry,
) -> core::result::Result<(), ParamsError> {
    send_encrypted_parameters_with(params, geom, |bytes| SensorFrameIo.xfer_tx(bytes))
}

pub(crate) const MODULE_REPLY_LENS: [usize; 2] = [0x4b, 0x4f];
static_assert!(MODULE_REPLY_LENS[0] <= MAX_REPLY);
static_assert!(MODULE_REPLY_LENS[1] <= MAX_REPLY);
static_assert!(MODULE_REPLY_LENS[0] != MODULE_REPLY_LENS[1]);

const MODULE_REPLY_ADJUST: usize = 11;
const MODULE_REPLY_AT: usize = 9;
static_assert!(MODULE_REPLY_AT == SESSION_REPLY_AT);
static_assert!(MODULE_REPLY_AT == CHALLENGE_REPLY_AT);
static_assert!(MODULE_REPLY_AT == SENSOR_SERIAL_AT);
static_assert!(MODULE_REPLY_ADJUST == MODULE_REPLY_AT + CRC_LEN);
static_assert!(MODULE_REPLY_LENS[0] > MODULE_REPLY_ADJUST);

fn send_module_challenge_with(
    challenge: &Params,
    io: &mut impl FrameIo,
) -> core::result::Result<(), ParamsError> {
    validate_params(challenge, &Geometry::MODULE_CHALLENGE)?;
    drain_stale_frames_with(io).map_err(ParamsError::Transfer)?;
    send_encrypted_parameters_with(challenge, &Geometry::MODULE_CHALLENGE, |bytes| {
        io.xfer_tx(bytes)
    })
}

pub(crate) fn send_module_challenge(challenge: &Params) -> core::result::Result<(), ParamsError> {
    send_module_challenge_with(challenge, &mut SensorFrameIo)
}

fn read_module_reply_ready_with(count: usize, io: &mut impl FrameIo) -> Result<KVec<u8>> {
    if !MODULE_REPLY_LENS.contains(&count) {
        return Err(EINVAL);
    }

    // Relayed unparsed to the enclave, op 0x32.
    let len = count - MODULE_REPLY_ADJUST;
    let mut out = KVec::with_capacity(len, GFP_KERNEL)?;
    out.resize(len, 0, GFP_KERNEL)?;
    read_frame_ready_with(count, MODULE_REPLY_AT, &mut out, io)?;
    Ok(out)
}

pub(crate) fn read_module_reply() -> Result<KVec<u8>> {
    let count = poll_until_ready_any(&MODULE_REPLY_LENS)?;
    read_module_reply_ready_with(count, &mut SensorFrameIo)
}

fn poll_until_ready_any(accepted: &[usize]) -> Result<usize> {
    for _ in 0..READ_POLL_ATTEMPTS {
        let st = status()?;
        if let Offset12::Available(count) = st.offset12() {
            let count = count as usize;
            if accepted.contains(&count) {
                return Ok(count);
            }
        }
        fsleep(Delta::from_millis(READ_POLL_MS));
    }
    Err(ETIMEDOUT)
}

pub(crate) fn send_session_share(share: &[u8; SESSION_SHARE_LEN]) -> Result<()> {
    drain_stale_frames()?;
    send_framed(TYPE_SESSION, share)
}

pub(crate) fn send_challenge(challenge: &[u8; CHALLENGE_LEN]) -> Result<()> {
    drain_stale_frames()?;
    send_framed(TYPE_SEQUENCE, challenge)
}

static_assert!(FRAME_HEADER + SESSION_SHARE_LEN == 0x2f);
static_assert!(FRAME_HEADER + CHALLENGE_LEN == 0x47);

fn poll_until_ready(expected: usize) -> Result<()> {
    for _ in 0..READ_POLL_ATTEMPTS {
        let st = status()?;
        if let Offset12::Available(count) = st.offset12() {
            if count as usize == expected {
                return Ok(());
            }
        }
        fsleep(Delta::from_millis(READ_POLL_MS));
    }
    Err(ETIMEDOUT)
}

const READ_POLL_MS: i64 = 5;
const READ_POLL_ATTEMPTS: usize = 200;

fn read_reply_ready(total: usize, buf: &mut [u8; MAX_REPLY]) -> Result<()> {
    if total > MAX_REPLY {
        return Err(EINVAL);
    }

    let mut cmd = [0u8; READ_CMD_LEN];
    cmd[..CMD_LEN].copy_from_slice(&CMD_READ_PREFIX);
    cmd[CMD_LEN..].copy_from_slice(&(total as u32).to_le_bytes());

    // SAFETY: `cmd` is `READ_CMD_LEN` bytes, `buf` is `MAX_REPLY` and `total`
    // is bounded by it; both live across the call and the shim writes only into
    // the receive buffer.
    check(unsafe {
        sep_sensor_xfer2(
            cmd.as_ptr().cast(),
            READ_CMD_LEN,
            buf.as_mut_ptr().cast(),
            total,
        )
    })
}

/// Frames the sensor still offered after the read that should have taken
/// them, and stale frames found on offer before a command. Both mean an
/// exchange went wrong on the bus; the caller reports them.
static REREADS: Atomic<u32> = Atomic::new(0);
static DRAINED: Atomic<u32> = Atomic::new(0);

/// Takes the counts of re-read and drained frames since the last call.
pub(crate) fn take_recoveries() -> (u32, u32) {
    (REREADS.xchg(0, Relaxed), DRAINED.xchg(0, Relaxed))
}

// A garbled read the sensor did not take is read once more, twice at most.
const FRAME_READS: usize = 3;
// Stale frames taken before a command; the sensor queues at most a couple.
const DRAIN_FRAMES: usize = 2;

/// A reply buffer, wiped however the read that fills it ends.
type FrameBuf = WipeBuf<MAX_REPLY>;

trait FrameIo {
    fn available(&mut self) -> Result<Option<u32>>;
    fn read_reply(&mut self, total: usize, buf: &mut [u8; MAX_REPLY]) -> Result<()>;
    fn xfer_tx(&mut self, bytes: &[u8]) -> Result<()>;
    fn record_reread(&mut self);
    fn record_drained(&mut self);
}

struct SensorFrameIo;

impl FrameIo for SensorFrameIo {
    fn available(&mut self) -> Result<Option<u32>> {
        Ok(status()?.available())
    }

    fn read_reply(&mut self, total: usize, buf: &mut [u8; MAX_REPLY]) -> Result<()> {
        read_reply_ready(total, buf)
    }

    fn xfer_tx(&mut self, bytes: &[u8]) -> Result<()> {
        // SAFETY: `bytes` is a live slice for the duration of the call; the
        // shim only reads from it and there is no receive buffer.
        check(unsafe { sep_sensor_xfer_tx(bytes.as_ptr().cast(), bytes.len()) })
    }

    fn record_reread(&mut self) {
        REREADS.fetch_add(1, Relaxed);
    }

    fn record_drained(&mut self) {
        DRAINED.fetch_add(1, Relaxed);
    }
}

fn frame_crc_valid(frame: &[u8]) -> bool {
    if frame.len() <= CRC_LEN {
        return false;
    }
    let split = frame.len() - CRC_LEN;
    u16::from_le_bytes([frame[split], frame[split + 1]]) == crc16_ansi(&frame[..split])
}

/// Takes any frame the sensor still offers before a new command, so the
/// reply to that command is not mistaken for, or queued behind, a stale one.
/// Fails if the sensor still offers a frame once the budget is spent: a
/// read is no proof the sensor took the frame.
fn drain_stale_frames_with(io: &mut impl FrameIo) -> Result<()> {
    for _ in 0..DRAIN_FRAMES {
        let Some(count) = io.available()?.filter(|n| *n != 0) else {
            return Ok(());
        };
        let count = count as usize;
        if count > MAX_REPLY {
            return Err(EIO);
        }
        let mut buf = FrameBuf::filled(0xff);
        io.read_reply(count, &mut buf.0)?;
        io.record_drained();
    }
    match io.available()? {
        None | Some(0) => Ok(()),
        Some(_) => Err(EBUSY),
    }
}

fn drain_stale_frames() -> Result<()> {
    drain_stale_frames_with(&mut SensorFrameIo)
}

/// Sends `cmd` and reads its `total`-byte reply, checking the reply's CRC.
fn command_frame(cmd: &[u8; CMD_LEN], total: usize, at: usize, out: &mut [u8]) -> Result<()> {
    drain_stale_frames()?;
    command(cmd)?;
    read_frame(total, at, out)
}

/// Reads an already-offered `total`-byte reply into a wiping buffer and checks
/// its CRC. A read the sensor did not take leaves the frame on offer at the
/// same length: only then is it read again.
fn read_frame_ready_with(
    total: usize,
    at: usize,
    out: &mut [u8],
    io: &mut impl FrameIo,
) -> Result<()> {
    if total <= CRC_LEN || total > MAX_REPLY {
        return Err(EINVAL);
    }
    let Some(end) = at.checked_add(out.len()) else {
        return Err(EINVAL);
    };
    if end > total - CRC_LEN {
        return Err(EINVAL);
    }

    let mut buf = FrameBuf::filled(0xff);
    for attempt in 0..FRAME_READS {
        if attempt > 0 {
            if io.available()? != Some(total as u32) {
                break;
            }
            io.record_reread();
        }
        io.read_reply(total, &mut buf.0)?;
        if frame_crc_valid(&buf.0[..total]) {
            out.copy_from_slice(&buf.0[at..end]);
            return Ok(());
        }
    }
    Err(EIO)
}

fn read_frame_ready(total: usize, at: usize, out: &mut [u8]) -> Result<()> {
    read_frame_ready_with(total, at, out, &mut SensorFrameIo)
}

/// Reads a `total`-byte reply once the sensor offers it and checks its CRC.
fn read_frame(total: usize, at: usize, out: &mut [u8]) -> Result<()> {
    if total <= CRC_LEN
        || total > MAX_REPLY
        || at
            .checked_add(out.len())
            .is_none_or(|end| end > total - CRC_LEN)
    {
        return Err(EINVAL);
    }
    poll_until_ready(total)?;
    read_frame_ready(total, at, out)
}

const MAX_REPLY: usize = 0x4f;
static_assert!(SESSION_REPLY_LEN <= MAX_REPLY);
static_assert!(CHALLENGE_REPLY_LEN <= MAX_REPLY);
static_assert!(SENSOR_SERIAL_REPLY_LEN <= MAX_REPLY);

pub(crate) const SENSOR_SERIAL_REPLY_LEN: usize = 0x1b;
pub(crate) const SENSOR_SERIAL_LEN: usize = 16;
pub(crate) const SENSOR_SERIAL_AT: usize = 9;
static_assert!(SENSOR_SERIAL_AT == SESSION_REPLY_AT);
static_assert!(SENSOR_SERIAL_AT + SENSOR_SERIAL_LEN <= SENSOR_SERIAL_REPLY_LEN - CRC_LEN);

pub(crate) struct SensorSerial([u8; SENSOR_SERIAL_LEN]);

impl SensorSerial {
    pub(crate) fn bytes(&self) -> &[u8; SENSOR_SERIAL_LEN] {
        &self.0
    }
}

pub(crate) fn read_sensor_serial() -> Result<SensorSerial> {
    let mut serial = [0u8; SENSOR_SERIAL_LEN];
    command_frame(&CMD_GET_SENSOR_SERIAL, SENSOR_SERIAL_REPLY_LEN, SENSOR_SERIAL_AT, &mut serial)?;
    Ok(SensorSerial(serial))
}

/// Read the nonce as one frame; a separate acknowledgment would consume it.
pub(crate) fn session_nonce() -> Result<[u8; 32]> {
    let mut value = [0; 32];
    command_frame(&CMD_GET_NONCE, 9 + value.len() + CRC_LEN, 9, &mut value)?;
    if value.iter().all(|byte| *byte == 0) {
        return Err(EIO);
    }
    Ok(value)
}

pub(crate) fn read_session_reply() -> Result<[u8; SESSION_SHARE_LEN]> {
    let mut share = [0u8; SESSION_SHARE_LEN];
    read_frame(SESSION_REPLY_LEN, SESSION_REPLY_AT, &mut share)?;
    Ok(share)
}

pub(crate) fn read_challenge_reply() -> Result<[u8; CHALLENGE_LEN]> {
    let mut reply = [0u8; CHALLENGE_LEN];
    read_frame(CHALLENGE_REPLY_LEN, CHALLENGE_REPLY_AT, &mut reply)?;
    Ok(reply)
}

pub(crate) fn send_patch(blob: &[u8]) -> Result<()> {
    if blob.is_empty() {
        return Err(EINVAL);
    }
    // SAFETY: `blob` is a live slice for the duration of the call and the shim
    // only reads from it; there is no receive buffer to write into.
    check(unsafe { sep_sensor_xfer_tx(blob.as_ptr().cast(), blob.len()) })
}

pub(crate) struct Status {
    pub(crate) state: u8,
    offset12: u32,
    pub(crate) raw: [u8; STATUS_LEN],
}

pub(crate) enum Offset12 {
    Identifier(u16),
    Available(u32),
    Undefined,
}

pub(crate) struct Identifier(u16);

impl Identifier {
    pub(crate) fn value(&self) -> u16 {
        self.0
    }
}

impl Status {
    /// The length of the frame the sensor offers, if it offers one.
    pub(crate) fn available(&self) -> Option<u32> {
        match self.offset12() {
            Offset12::Available(n) => Some(n),
            _ => None,
        }
    }

    pub(crate) fn offset12(&self) -> Offset12 {
        match self.state {
            STATE_IDLE => Offset12::Identifier(u16::from_le_bytes([
                self.raw[STATUS_IDENTIFIER],
                self.raw[STATUS_IDENTIFIER + 1],
            ])),
            STATE_DATA_READY => Offset12::Available(self.offset12),
            _ => Offset12::Undefined,
        }
    }

    pub(crate) fn identifier_to_register(&self) -> Option<Identifier> {
        match self.offset12() {
            Offset12::Identifier(0) => None,
            Offset12::Identifier(value) => Some(Identifier(value)),
            Offset12::Available(_) | Offset12::Undefined => None,
        }
    }

    pub(crate) fn patch_ack(&self) -> u8 {
        self.raw[STATUS_PATCH_ACK]
    }

    /// The sensor's finger detector sees a finger.
    pub(crate) fn finger_present(&self) -> bool {
        self.raw[STATUS_FLAGS] & FLAG_FINGER != 0
    }

    pub(crate) fn is_silent(&self) -> bool {
        self.raw.iter().all(|b| *b == 0)
    }
}

pub(crate) fn status() -> Result<Status> {
    let mut tx = [0xffu8; STATUS_XFER_LEN];
    tx[..CMD_LEN].copy_from_slice(&CMD_GET_STATUS);
    let mut rx = [0u8; STATUS_XFER_LEN];

    // SAFETY: both buffers are `STATUS_XFER_LEN` bytes and live across the call.
    check(unsafe { sep_sensor_xfer(tx.as_ptr().cast(), rx.as_mut_ptr().cast(), STATUS_XFER_LEN) })?;

    Ok(Status::parse(&rx))
}

impl Status {
    /// Decodes the 23 bytes a GET_STATUS transfer reads back.
    fn parse(rx: &[u8; STATUS_XFER_LEN]) -> Status {
        let mut raw = [0u8; STATUS_LEN];
        raw.copy_from_slice(&rx[STATUS_AT..STATUS_AT + STATUS_LEN]);

        Status {
            state: rx[STATUS_STATE],
            offset12: u32::from_le_bytes([
                rx[STATUS_COUNT],
                rx[STATUS_COUNT + 1],
                rx[STATUS_COUNT + 2],
                rx[STATUS_COUNT + 3],
            ]),
            raw,
        }
    }

    /// No finger is on the sensor: it is idle or armed for a finger, and its
    /// finger detector is clear. After PAUSE_CAPTURE this is the lift. A
    /// sensor that needs its patch counts too, so the capture reports it.
    /// Silent (all-zero) status reads are never treated as finger-off.
    pub(crate) fn finger_off(&self) -> bool {
        !self.is_silent()
            && (self.state == STATE_NEEDS_PATCH
                || (matches!(self.state, STATE_IDLE | STATE_ARMED) && !self.finger_present()))
    }
}

pub(crate) struct Capture(KVec<u8>);

impl Capture {
    pub(crate) fn bytes(&self) -> &[u8] {
        &self.0
    }
}

impl Drop for Capture {
    fn drop(&mut self) {
        wipe_bytes(&mut self.0);
    }
}

pub(crate) enum CaptureError {
    Length(u32),
    Bus(Error),
    NoMemory,
    Checksum { advertised: u16, computed: u16 },
}

pub(crate) fn read_capture(length: u32) -> core::result::Result<Capture, CaptureError> {
    let len = length as usize;
    if length == 0 || len > MAX_CAPTURE || len <= CRC_LEN {
        return Err(CaptureError::Length(length));
    }

    let mut cmd = [0u8; READ_CMD_LEN];
    cmd[..CMD_LEN].copy_from_slice(&CMD_READ_PREFIX);
    cmd[CMD_LEN..].copy_from_slice(&length.to_le_bytes());

    let mut buf = KVec::with_capacity(len, GFP_KERNEL).map_err(|_| CaptureError::NoMemory)?;
    buf.resize(len, 0xff, GFP_KERNEL)
        .map_err(|_| CaptureError::NoMemory)?;

    // Install the wiping owner before SPI can write image bytes. Both bus
    // failures and rejected checksums must wipe the receive buffer too.
    let mut capture = Capture(buf);
    let buf = &mut capture.0;

    // SAFETY: `cmd` is `READ_CMD_LEN` bytes and `buf` is `len` bytes; both live
    // across the call, and the shim writes only into the receive buffer.
    let rc = unsafe {
        sep_sensor_xfer2(
            cmd.as_ptr().cast(),
            READ_CMD_LEN,
            buf.as_mut_ptr().cast(),
            len,
        )
    };
    if rc < 0 {
        return Err(CaptureError::Bus(Error::from_errno(rc)));
    }

    let split = len - CRC_LEN;
    let advertised = u16::from_le_bytes([buf[split], buf[split + 1]]);
    // CRC-16/ANSI, not CCITT-FALSE.
    let computed = crc16_ansi(&buf[..split]);
    if advertised != computed {
        return Err(CaptureError::Checksum {
            advertised,
            computed,
        });
    }

    Ok(capture)
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_sensor_status)]
mod status_tests {
    use super::*;

    // GET_STATUS replies the J700 sensor gave macOS 26.6.2, read from the
    // AppleBiometricSensor unified log of our own traces
    // (traces/touchid/20261107-macos-ident, an LA prompt with three misses
    // and a match; and a Setup Assistant enrolment). Each is paired with what
    // macOS's driver concluded: finger on, or finger off / no finger.
    const fn rx(state: u8, sub: u8, flags: u8, tail: [u8; 4]) -> [u8; STATUS_XFER_LEN] {
        [
            0, 0, 0, 0, 0, 0, 0, 0x80, 0x20, 0, 0x10, 0, 0, 0, state, sub, 0xa1, 0, flags, tail[0],
            tail[1], tail[2], tail[3],
        ]
    }
    const IDENT: [u8; 4] = [0x56, 0x33, 0x02, 0x02];
    const IDLE_LIFTED: [u8; STATUS_XFER_LEN] = rx(0x00, 0x00, 0x0c, IDENT);
    const IDLE_AFTER_IDLE_CMD: [u8; STATUS_XFER_LEN] = rx(0x00, 0x00, 0x5c, IDENT);
    const ARMED_EMPTY: [u8; STATUS_XFER_LEN] = rx(0x11, 0x06, 0x0c, [0, 0, 0, 0]);
    const ARMED_FINGER: [u8; STATUS_XFER_LEN] = rx(0x11, 0x02, 0x0e, [0x80, 0, 0, 0x80]);
    const FINGER_ON: [u8; STATUS_XFER_LEN] = rx(0x13, 0x00, 0x0e, [0, 0, 0, 0]);
    const FRAME_READY: [u8; STATUS_XFER_LEN] = rx(0x07, 0x00, 0x8e, [0, 0x72, 0, 0]);
    const IMAGING: [u8; STATUS_XFER_LEN] = rx(0x16, 0x03, 0x0e, [0x04, 0x06, 0x18, 0x1d]);

    #[test]
    fn decodes_the_statuses_macos_saw() {
        for (bytes, off) in [
            (IDLE_LIFTED, true),
            (IDLE_AFTER_IDLE_CMD, true),
            (ARMED_EMPTY, true),
            (ARMED_FINGER, false),
            (FINGER_ON, false),
            (FRAME_READY, false),
            (IMAGING, false),
        ] {
            let st = Status::parse(&bytes);
            assert_eq!(st.finger_off(), off);
            assert_eq!(st.finger_present(), !off);
        }
        assert_eq!(Status::parse(&FRAME_READY).available(), Some(0x7200));
        assert_eq!(Status::parse(&ARMED_EMPTY).available(), None);
        assert_eq!(Status::parse(&FINGER_ON).state, STATE_READING);
    }

    // Prompt 1 of the 17:32 trace, status by status: three touches, each
    // paused after its frames, then lifted. A lift detector that arms on the
    // first finger_off() after a touch must fire exactly where macOS logged
    // FingerOFF and re-armed (07.042, 08.537, 09.910), never on a frame.
    #[test]
    fn replays_three_back_to_back_touches() {
        let seq = [
            (FINGER_ON, false),   // 06.356 touch 1 lands
            (FRAME_READY, false), // 06.437 .. 06.702 frames (match + tail)
            (FRAME_READY, false),
            (IDLE_LIFTED, true),  // 07.042 lift -> START_CAPTURE
            (ARMED_EMPTY, false), // 07.043 armed, waiting
            (FINGER_ON, false),   // 07.728 touch 2
            (FRAME_READY, false),
            (IDLE_LIFTED, true),  // 08.537 lift
            (ARMED_EMPTY, false),
            (FINGER_ON, false),   // 09.077 touch 3
            (FRAME_READY, false),
            (IDLE_LIFTED, true),  // 09.910 lift
        ];
        let mut touched = false;
        let mut lifts = 0;
        for (bytes, macos_lift) in seq {
            let st = Status::parse(&bytes);
            let lift = touched && st.finger_off();
            assert_eq!(lift, macos_lift);
            if st.finger_present() {
                touched = true;
            }
            if lift {
                touched = false;
                lifts += 1;
            }
        }
        assert_eq!(lifts, 3);
    }

    // Touch ID's lift detector is not the J700's alone. It reads the state
    // byte and the finger bit, nothing that names the part, so a status from
    // any Mesa revision a profile names decodes to the same verdict: 0x3352
    // (M1, M1 Pro/Max, M2, M2 Pro/Max, M3) as well as 0x3356 (J700, J616s,
    // J616c, J713). The idle status carries the revision, and it reads back.
    #[test]
    fn lift_detection_is_the_same_for_every_sensor_revision() {
        for id in KNOWN_IDENTIFIERS {
            let [lo, hi] = id.to_le_bytes();
            let ident = [lo, hi, 0x02, 0x02];
            let idle = Status::parse(&rx(0x00, 0x00, 0x0c, ident));
            assert_eq!(idle.identifier_to_register().map(|i| i.value()), Some(id));
            for (bytes, off) in [
                (rx(0x00, 0x00, 0x0c, ident), true),
                (rx(0x00, 0x00, 0x5c, ident), true),
                (rx(0x00, 0x00, 0x0e, ident), false),
                (rx(0x11, 0x06, 0x0c, [0, 0, 0, 0]), true),
                (rx(0x11, 0x02, 0x0e, [0x80, 0, 0, 0x80]), false),
                (rx(0x13, 0x00, 0x0e, [0, 0, 0, 0]), false),
                (rx(0x07, 0x00, 0x8e, [0, 0x72, 0, 0]), false),
                (rx(STATE_NEEDS_PATCH, 0x00, 0x0c, [0, 0, 0, 0]), true),
            ] {
                assert_eq!(Status::parse(&bytes).finger_off(), off);
            }
        }
    }

    #[test]
    fn rejects_silent_and_all_ones_bus_reads() {
        // An all-zero transfer (powered-off sensor or MISO held low) decodes
        // to STATE_IDLE with no finger flag, but must never report finger_off().
        let zero = Status::parse(&[0u8; STATUS_XFER_LEN]);
        assert!(zero.is_silent());
        assert!(!zero.finger_present());
        assert!(!zero.finger_off());

        // Nonzero command-phase bytes before an all-zero 16-byte status payload
        // are still silent and must not report finger_off().
        let mut silent_payload = [0u8; STATUS_XFER_LEN];
        silent_payload[..STATUS_AT].fill(0xff);
        let silent = Status::parse(&silent_payload);
        assert!(silent.is_silent());
        assert!(!silent.finger_off());

        // All-0xff floating MISO bus read must also report finger_off() == false.
        let ones = Status::parse(&[0xffu8; STATUS_XFER_LEN]);
        assert!(!ones.is_silent());
        assert!(!ones.finger_off());

        // Genuine live statuses remain non-silent and keep their lift verdict.
        for bytes in [
            IDLE_LIFTED,
            ARMED_EMPTY,
            rx(STATE_NEEDS_PATCH, 0x00, 0x0c, [0, 0, 0, 0]),
        ] {
            let st = Status::parse(&bytes);
            assert!(!st.is_silent());
            assert!(st.finger_off());
        }
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_sensor_framing)]
mod framing_tests {
    use super::*;

    fn make_valid_frame(total: usize, seed: u8) -> [u8; MAX_REPLY] {
        let mut buf = [0u8; MAX_REPLY];
        let split = total - CRC_LEN;
        for (i, b) in buf[..split].iter_mut().enumerate() {
            *b = seed.wrapping_add(i as u8);
        }
        let crc = crc16_ansi(&buf[..split]);
        buf[split..total].copy_from_slice(&crc.to_le_bytes());
        buf
    }

    struct MockFrameIo<'a> {
        available_seq: &'a [Option<u32>],
        available_idx: usize,
        replies: &'a [[u8; MAX_REPLY]],
        reply_idx: usize,
        read_lens: [usize; 4],
        read_calls: usize,
        tx_calls: usize,
        last_tx: [u8; ENCRYPTED_TRANSFER_MAX],
        last_tx_len: usize,
        drained_before_tx: u32,
        rereads: u32,
        drained: u32,
    }

    impl<'a> MockFrameIo<'a> {
        fn new(available_seq: &'a [Option<u32>], replies: &'a [[u8; MAX_REPLY]]) -> Self {
            Self {
                available_seq,
                available_idx: 0,
                replies,
                reply_idx: 0,
                read_lens: [0; 4],
                read_calls: 0,
                tx_calls: 0,
                last_tx: [0; ENCRYPTED_TRANSFER_MAX],
                last_tx_len: 0,
                drained_before_tx: 0,
                rereads: 0,
                drained: 0,
            }
        }
    }

    impl FrameIo for MockFrameIo<'_> {
        fn available(&mut self) -> Result<Option<u32>> {
            let val = self
                .available_seq
                .get(self.available_idx)
                .copied()
                .unwrap_or(None);
            self.available_idx += 1;
            Ok(val)
        }

        fn read_reply(&mut self, total: usize, buf: &mut [u8; MAX_REPLY]) -> Result<()> {
            if self.read_calls < self.read_lens.len() {
                self.read_lens[self.read_calls] = total;
            }
            self.read_calls += 1;
            let src = &self.replies[self.reply_idx];
            self.reply_idx += 1;
            buf[..total].copy_from_slice(&src[..total]);
            Ok(())
        }

        fn xfer_tx(&mut self, bytes: &[u8]) -> Result<()> {
            self.drained_before_tx = self.drained;
            self.tx_calls += 1;
            self.last_tx_len = bytes.len();
            self.last_tx[..bytes.len()].copy_from_slice(bytes);
            Ok(())
        }

        fn record_reread(&mut self) {
            self.rereads += 1;
        }

        fn record_drained(&mut self) {
            self.drained += 1;
        }
    }

    #[test]
    fn frame_crc_rejects_short_and_corrupt_frames() {
        assert!(!frame_crc_valid(&[]));
        assert!(!frame_crc_valid(&[0x00]));
        assert!(!frame_crc_valid(&[0x00, 0x00]));
        assert!(!frame_crc_valid(&[0xff, 0xff]));

        for total in MODULE_REPLY_LENS {
            let mut frame = make_valid_frame(total, 0x31);
            assert!(frame_crc_valid(&frame[..total]));

            frame[0] ^= 0x01;
            assert!(!frame_crc_valid(&frame[..total]));
            frame[0] ^= 0x01;

            frame[MODULE_REPLY_AT] ^= 0x80;
            assert!(!frame_crc_valid(&frame[..total]));
            frame[MODULE_REPLY_AT] ^= 0x80;

            frame[total - 1] ^= 0x01;
            assert!(!frame_crc_valid(&frame[..total]));
        }
    }

    #[test]
    fn read_frame_ready_retries_aborts_and_bounds_checks() {
        let valid = make_valid_frame(SESSION_REPLY_LEN, 0x10);
        let mut corrupt = valid;
        corrupt[SESSION_REPLY_AT] ^= 0xff;

        // Corrupt attempt 0, sensor still offers the frame -> attempt 1 succeeds.
        let avail = [Some(SESSION_REPLY_LEN as u32)];
        let replies = [corrupt, valid];
        let mut io = MockFrameIo::new(&avail, &replies);
        let mut out = [0u8; SESSION_SHARE_LEN];
        assert!(
            read_frame_ready_with(SESSION_REPLY_LEN, SESSION_REPLY_AT, &mut out, &mut io).is_ok()
        );
        assert_eq!(
            out,
            valid[SESSION_REPLY_AT..SESSION_REPLY_AT + SESSION_SHARE_LEN]
        );
        assert_eq!(io.read_calls, 2);
        assert_eq!(io.rereads, 1);

        // Corrupt attempt 0, sensor consumed frame -> abort immediately without re-read.
        let avail_gone = [None];
        let replies_one = [corrupt];
        let mut io = MockFrameIo::new(&avail_gone, &replies_one);
        let mut out = [0xaa; SESSION_SHARE_LEN];
        assert_eq!(
            read_frame_ready_with(SESSION_REPLY_LEN, SESSION_REPLY_AT, &mut out, &mut io),
            Err(EIO)
        );
        assert_eq!(io.read_calls, 1);
        assert_eq!(io.rereads, 0);
        assert!(out.iter().all(|b| *b == 0xaa));

        // Corrupt on all FRAME_READS attempts -> EIO after FRAME_READS - 1 rereads.
        let avail_all = [
            Some(SESSION_REPLY_LEN as u32),
            Some(SESSION_REPLY_LEN as u32),
        ];
        let replies_all = [corrupt, corrupt, corrupt];
        let mut io = MockFrameIo::new(&avail_all, &replies_all);
        let mut out = [0u8; SESSION_SHARE_LEN];
        assert_eq!(
            read_frame_ready_with(SESSION_REPLY_LEN, SESSION_REPLY_AT, &mut out, &mut io),
            Err(EIO)
        );
        assert_eq!(io.read_calls, FRAME_READS);
        assert_eq!(io.rereads as usize, FRAME_READS - 1);

        // Bounds checks reject short/oversized frames before touching SPI.
        let mut io = MockFrameIo::new(&[], &[]);
        let mut tiny = [0u8; 1];
        assert_eq!(
            read_frame_ready_with(CRC_LEN, 0, &mut [], &mut io),
            Err(EINVAL)
        );
        assert_eq!(
            read_frame_ready_with(MAX_REPLY + 1, 0, &mut tiny, &mut io),
            Err(EINVAL)
        );
        assert_eq!(
            read_frame_ready_with(
                SESSION_REPLY_LEN,
                SESSION_REPLY_LEN - CRC_LEN,
                &mut tiny,
                &mut io
            ),
            Err(EINVAL)
        );
        assert_eq!(io.read_calls, 0);
    }

    #[test]
    fn read_module_reply_validates_crc_retries_and_slices_both_lengths() {
        for (idx, &count) in MODULE_REPLY_LENS.iter().enumerate() {
            let expected_len = count - MODULE_REPLY_ADJUST;
            let valid = make_valid_frame(count, 0x40 + idx as u8);
            let mut corrupt = valid;
            corrupt[count - 1] ^= 0x55;

            let avail = [Some(count as u32)];
            let replies = [corrupt, valid];
            let mut io = MockFrameIo::new(&avail, &replies);
            let reply = read_module_reply_ready_with(count, &mut io);
            assert!(reply.is_ok());
            if let Ok(reply) = reply {
                assert_eq!(reply.len(), expected_len);
                assert_eq!(
                    &reply[..],
                    &valid[MODULE_REPLY_AT..MODULE_REPLY_AT + expected_len]
                );
            }
            assert_eq!(io.read_calls, 2);
            assert_eq!(io.rereads, 1);

            // Corrupt frame without re-offer must fail with EIO instead of returning bad bytes.
            let avail_gone = [None];
            let replies_one = [corrupt];
            let mut io = MockFrameIo::new(&avail_gone, &replies_one);
            assert_eq!(
                read_module_reply_ready_with(count, &mut io).err(),
                Some(EIO)
            );
            assert_eq!(io.read_calls, 1);
            assert_eq!(io.rereads, 0);
        }

        // Unexpected length rejected before SPI I/O.
        let mut io = MockFrameIo::new(&[], &[]);
        assert_eq!(
            read_module_reply_ready_with(SESSION_REPLY_LEN, &mut io).err(),
            Some(EINVAL)
        );
        assert_eq!(io.read_calls, 0);
    }

    #[test]
    fn send_module_challenge_drains_stale_frames_before_tx() {
        let mut blob = KVec::new();
        assert!(blob
            .resize(
                Geometry::MODULE_CHALLENGE.payload_capacity(),
                0x5c,
                GFP_KERNEL
            )
            .is_ok());
        let challenge = Params::new(blob);

        // Two stale frames (including a 0x4b frame colliding with MODULE_REPLY_LENS[0])
        // are drained before sending the encrypted challenge frame.
        let avail = [
            Some(CHALLENGE_REPLY_LEN as u32),
            Some(SESSION_REPLY_LEN as u32),
            None,
        ];
        let stale = [
            make_valid_frame(CHALLENGE_REPLY_LEN, 0x77),
            make_valid_frame(SESSION_REPLY_LEN, 0x88),
        ];
        let mut io = MockFrameIo::new(&avail, &stale);
        assert!(send_module_challenge_with(&challenge, &mut io).is_ok());
        assert_eq!(io.drained, 2);
        assert_eq!(io.drained_before_tx, 2);
        assert_eq!(io.read_calls, 2);
        assert_eq!(io.read_lens[0], CHALLENGE_REPLY_LEN);
        assert_eq!(io.read_lens[1], SESSION_REPLY_LEN);
        assert_eq!(io.tx_calls, 1);
        assert_eq!(io.last_tx_len, Geometry::MODULE_CHALLENGE.transfer);
        assert_eq!(io.last_tx[0], 0x80);
        assert_eq!(io.last_tx[1], TYPE_ENCRYPTED);
        assert!(frame_crc_valid(
            &io.last_tx[..Geometry::MODULE_CHALLENGE.declared]
        ));

        // Stuck stale queue fails with EBUSY and never transmits.
        let avail_stuck = [
            Some(CHALLENGE_REPLY_LEN as u32),
            Some(CHALLENGE_REPLY_LEN as u32),
            Some(CHALLENGE_REPLY_LEN as u32),
        ];
        let mut io = MockFrameIo::new(&avail_stuck, &stale);
        assert!(matches!(
            send_module_challenge_with(&challenge, &mut io),
            Err(ParamsError::Transfer(e)) if e == EBUSY
        ));
        assert_eq!(io.drained, 2);
        assert_eq!(io.tx_calls, 0);

        // Oversized stale frame fails with EIO and never transmits.
        let avail_big = [Some((MAX_REPLY + 1) as u32)];
        let mut io = MockFrameIo::new(&avail_big, &[]);
        assert!(matches!(
            send_module_challenge_with(&challenge, &mut io),
            Err(ParamsError::Transfer(e)) if e == EIO
        ));
        assert_eq!(io.tx_calls, 0);

        // Empty and oversized challenge payloads fail before draining SPI.
        let empty = Params::new(KVec::new());
        let mut io = MockFrameIo::new(&avail_stuck, &stale);
        assert!(matches!(
            send_module_challenge_with(&empty, &mut io),
            Err(ParamsError::Empty)
        ));
        assert_eq!(io.read_calls, 0);
        assert_eq!(io.tx_calls, 0);

        let mut too_long_blob = KVec::new();
        assert!(too_long_blob
            .resize(
                Geometry::MODULE_CHALLENGE.payload_capacity() + 1,
                0x11,
                GFP_KERNEL
            )
            .is_ok());
        let too_long = Params::new(too_long_blob);
        assert!(matches!(
            send_module_challenge_with(&too_long, &mut io),
            Err(ParamsError::TooLong(65, 64))
        ));
        assert_eq!(io.read_calls, 0);
        assert_eq!(io.tx_calls, 0);
    }

    #[test]
    fn wipe_buf_and_framed_tx_wipe_stack_buffers_on_drop() {
        let mut framed = core::mem::ManuallyDrop::new(WipeBuf::<
            { FRAME_HEADER + MAX_FRAME_PAYLOAD },
        >::filled(0xa5));
        // SAFETY: `framed` is initialized and never dropped again.
        unsafe { core::ptr::drop_in_place(&mut *framed) };
        let ptr = (&raw const framed).cast::<u8>();
        for i in 0..(FRAME_HEADER + MAX_FRAME_PAYLOAD) {
            // SAFETY: `framed` remains live stack storage for its full size.
            assert_eq!(unsafe { core::ptr::read_volatile(ptr.add(i)) }, 0);
        }

        let mut enc = core::mem::ManuallyDrop::new(WipeBuf::<ENCRYPTED_TRANSFER_MAX>::filled(0x5a));
        // SAFETY: `enc` is initialized and never dropped again.
        unsafe { core::ptr::drop_in_place(&mut *enc) };
        let ptr = (&raw const enc).cast::<u8>();
        for i in 0..ENCRYPTED_TRANSFER_MAX {
            // SAFETY: `enc` remains live stack storage for its full size.
            assert_eq!(unsafe { core::ptr::read_volatile(ptr.add(i)) }, 0);
        }

        let mut rx = core::mem::ManuallyDrop::new(FrameBuf::filled(0xff));
        // SAFETY: `rx` is initialized and never dropped again.
        unsafe { core::ptr::drop_in_place(&mut *rx) };
        let ptr = (&raw const rx).cast::<u8>();
        for i in 0..MAX_REPLY {
            // SAFETY: `rx` remains live stack storage for its full size.
            assert_eq!(unsafe { core::ptr::read_volatile(ptr.add(i)) }, 0);
        }

        let share = [0x3cu8; SESSION_SHARE_LEN];
        let mut captured_len = 0usize;
        let mut captured_hdr = [0u8; FRAME_HEADER];
        assert!(send_framed_with(TYPE_SESSION, &share, |bytes| {
            captured_len = bytes.len();
            captured_hdr.copy_from_slice(&bytes[..FRAME_HEADER]);
            Ok(())
        })
        .is_ok());
        assert_eq!(captured_len, FRAME_HEADER + SESSION_SHARE_LEN);
        assert_eq!(captured_hdr[0], 0x80);
        assert_eq!(captured_hdr[1], TYPE_SESSION);
        assert_eq!(
            u16::from_le_bytes([captured_hdr[FRAME_LEN_AT], captured_hdr[FRAME_LEN_AT + 1]])
                as usize,
            FRAME_HEADER + SESSION_SHARE_LEN
        );

        let too_big = [0u8; MAX_FRAME_PAYLOAD + 1];
        assert_eq!(
            send_framed_with(TYPE_SEQUENCE, &too_big, |_| Ok(())),
            Err(EINVAL)
        );
    }
}
