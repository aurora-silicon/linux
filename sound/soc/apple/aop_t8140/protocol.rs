// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple T8140 AOP audio EPIC protocol definitions and helpers.
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

use core::{
    mem,
    ptr,
    slice, //
};

use kernel::{
    bindings,
    prelude::*,
    soc::apple::aop::from_fourcc,
    sync::atomic::Relaxed, //
};

use super::SndSocT8140AopData;

pub(super) const EPIC_SUBTYPE_WRAPPED_CALL: u16 = 0x20;
pub(super) const EPIC_SUBTYPE_PRODUCER_REPORT: u16 = 0x20;
const CALLTYPE_AUDIO_ATTACH_DEVICE: u32 = 0xc3000002;
const CALLTYPE_AUDIO_GET_PROP: u32 = 0xc3000004;
const CALLTYPE_AUDIO_SET_PROP: u32 = 0xc3000005;
pub(super) const AUDIO_DEV_LPAI: u32 = from_fourcc(b"lpai");
pub(super) const PROP_POWER_STATE: u32 = 200;
pub(super) const PROP_POWER_REQUEST: u32 = 202;
const PROP_CHANNEL_CONTROL: u32 = 300;
const PROP_STREAM_FORMAT: u32 = 301;
const PROP_RING_GEOMETRY: u32 = 302;
/// Output services: 4-byte boolean, 1 mutes (with the firmware's ramp).
pub(super) const PROP_OUTPUT_MUTE: u32 = 700;
pub(super) const POWER_STATE_RUN: u32 = from_fourcc(b"runn");
pub(super) const POWER_STATE_IDLE: u32 = from_fourcc(b"idle");

pub(super) const AUDIO_DEV_SPKR: u32 = from_fourcc(b"spkr");
pub(super) const AUDIO_DEV_TAP: u32 = from_fourcc(b"tap ");
pub(super) const AUDIO_DEV_COUT: u32 = from_fourcc(b"cout");
pub(super) const AUDIO_DEV_CIN: u32 = from_fourcc(b"cin ");
/// The high-quality microphone array (ADT /arm-io/iop-audio-controller/
/// audio-hp-mic, identifier 'iaph' -- ADT FourCCs are byte-reversed).  Unlike
/// `lpai` it is the machine's only `iop-audio-s` stream: its data comes back
/// over leap-s ADMAC RX0, not the AOP source ring.
pub(super) const AUDIO_DEV_HPAI: u32 = from_fourcc(b"hpai");
/// kIOReturnBusy from the firmware: the device is already attached.
const AUDIO_RET_BUSY: u32 = 0xe00002d5;
pub(super) const SPKR_POWER_STATE_PW0: u32 = from_fourcc(b"pw0 ");
pub(super) const SPKR_POWER_STATE_PWRD: u32 = from_fourcc(b"pwrd");

/// The low-power microphone stream: 16 kHz stereo S32 in a 512 KiB ring
/// reported every 3,200 frames.
pub(super) const LPAI_RATE: u32 = 16000;
pub(super) const LPAI_CHANNELS: u32 = 2;
pub(super) const LPAI_FRAME_BYTES: usize = 8;
pub(super) const RING_BYTES: usize = 0x80000;
const LPAI_PERIOD_FRAMES: usize = 3200;
pub(super) const LPAI_PERIOD_BYTES: usize = LPAI_PERIOD_FRAMES * LPAI_FRAME_BYTES;
pub(super) const LPAI_PERIODS_MAX: u32 = 16;
pub(super) const REPORT_MIN_LEN: usize = 0x68;

/// The high-quality microphone array: 48 kHz stereo float32 over the LEAP
/// ADMAC.
pub(super) const HPAI_RATE: u32 = 48000;
pub(super) const HPAI_CHANNELS: u32 = 2;

/// Firmware power requests carry a timestamp in the 24 MHz always-on
/// timebase; the architected counter runs at a different rate (1 GHz on
/// T8140), so its reading is converted.
const AOP_TIMEBASE_HZ: u64 = 24_000_000;

fn aop_counter_ticks(counter: u64, frequency: u64) -> Result<u64> {
    if frequency == 0 || frequency > u64::from(u32::MAX) {
        return Err(EINVAL);
    }
    // Split whole seconds from the remainder to avoid overflowing a u64
    // multiplication on an otherwise ordinary long-running system.
    let seconds = counter / frequency;
    let remainder = (counter % frequency) * AOP_TIMEBASE_HZ / frequency;
    seconds
        .checked_mul(AOP_TIMEBASE_HZ)
        .and_then(|ticks| ticks.checked_add(remainder))
        .ok_or(EOVERFLOW)
}

fn aop_timestamp() -> Result<u64> {
    // SAFETY: both helpers read the architected timer through the arch timer
    // layer and take no arguments.
    let (counter, rate) = unsafe { (bindings::arch_timer_counter(), bindings::arch_timer_rate()) };
    aop_counter_ticks(counter, u64::from(rate))
}

/// Little-endian field readers for firmware replies and reports.
pub(super) fn le_u32(buf: &[u8], off: usize) -> Result<u32> {
    let b = buf.get(off..off + 4).ok_or(EINVAL)?;
    Ok(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
}

pub(super) fn le_u64(buf: &[u8], off: usize) -> Result<u64> {
    let b = buf.get(off..off + 8).ok_or(EINVAL)?;
    Ok(u64::from_le_bytes([
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
    ]))
}

#[repr(C, packed(4))]
#[derive(Clone, Copy, Default)]
struct AudioAttachDevice {
    _zero0: u32,
    unk0: u32,
    calltype: u32,
    _zero1: [u8; 16],
    cookie: u32,
    len: u64,
    dev_id: u32,
    _zero2: u32,
}

impl AudioAttachDevice {
    fn new(dev_id: u32) -> AudioAttachDevice {
        AudioAttachDevice {
            unk0: 0xffffffff,
            calltype: CALLTYPE_AUDIO_ATTACH_DEVICE,
            len: 0x2c,
            dev_id,
            ..AudioAttachDevice::default()
        }
    }
}

#[repr(C, packed(4))]
#[derive(Clone, Copy, Default)]
pub(super) struct AudioGetDeviceProp {
    _zero0: u32,
    unk0: u32,
    calltype: u32,
    _zero1: [u8; 16],
    _pad0: u32,
    len: u64,
    dev_id: u32,
    modifier: u32,
    unk6: u32,
}

impl AudioGetDeviceProp {
    pub(super) fn new(dev_id: u32, modifier: u32) -> AudioGetDeviceProp {
        AudioGetDeviceProp {
            unk0: 0xffffffff,
            calltype: CALLTYPE_AUDIO_GET_PROP,
            len: 0x30,
            dev_id,
            modifier,
            unk6: 1,
            ..AudioGetDeviceProp::default()
        }
    }
}

#[repr(C, packed(4))]
#[derive(Clone, Copy, Default)]
pub(super) struct AudioSetDeviceProp<T: Copy + Default> {
    _zero0: u32,
    unk0: u32,
    calltype: u32,
    _zero1: [u8; 16],
    _pad0: u32,
    len: u64,
    dev_id: u32,
    modifier: u32,
    len2: u32,
    data: T,
}

impl<T: Copy + Default> AudioSetDeviceProp<T> {
    pub(super) fn new(dev_id: u32, modifier: u32, data: T) -> AudioSetDeviceProp<T> {
        AudioSetDeviceProp {
            unk0: 0xffffffff,
            calltype: CALLTYPE_AUDIO_SET_PROP,
            len: mem::size_of::<T>() as u64 + 0x30,
            dev_id,
            modifier,
            len2: mem::size_of::<T>() as u32,
            data,
            ..AudioSetDeviceProp::default()
        }
    }
}

/// Property 300: supported / enabled / history channel masks.
#[repr(C, packed(4))]
#[derive(Clone, Copy, Default)]
struct ChannelControl {
    supported: u32,
    enabled: u32,
    history: u32,
}

/// Property 202, the power request: the device (the FourCC for the output
/// services, 0 for lpai), a per-device request sequence, the request time
/// in the firmware's 24 MHz timebase, the target state FourCC and a
/// parameter (1 for lpai, 0 for the output services).
#[repr(C, packed(4))]
#[derive(Clone, Copy, Default)]
pub(super) struct PowerRequest {
    dev_id: u32,
    sequence: u32,
    timestamp: u64,
    _zero0: u32,
    state: u32,
    param: u32,
    _zero1: [u8; 20],
}

impl PowerRequest {
    pub(super) fn new(dev_id: u32, sequence: u32, state: u32, param: u32) -> Result<PowerRequest> {
        Ok(PowerRequest {
            dev_id,
            sequence,
            timestamp: aop_timestamp()?,
            state,
            param,
            ..PowerRequest::default()
        })
    }
}

#[derive(Debug, PartialEq, Eq)]
pub(super) enum ProducerReportError {
    Short,
    Overflow,
}

pub(super) fn producer_position(
    report: &[u8],
) -> core::result::Result<(u64, u64), ProducerReportError> {
    if report.len() < REPORT_MIN_LEN {
        return Err(ProducerReportError::Short);
    }
    let count = le_u64(report, 0x40).map_err(|_| ProducerReportError::Short)?;
    let absolute = count
        .checked_add(1)
        .and_then(|frames| frames.checked_mul(LPAI_FRAME_BYTES as u64))
        .ok_or(ProducerReportError::Overflow)?;
    let cursor = le_u64(report, 0x60).map_err(|_| ProducerReportError::Short)?;
    Ok((absolute, cursor))
}

pub(super) fn producer_cursor_matches(absolute: u64, cursor: u64, ring_bytes: usize) -> bool {
    ring_bytes != 0 && cursor == absolute % ring_bytes as u64
}

impl SndSocT8140AopData {
    pub(super) fn epic_wrapped_call<T>(&self, data: &T) -> Result<u32> {
        // SAFETY: T is a plain packed firmware record.
        let msg_bytes =
            unsafe { slice::from_raw_parts(ptr::from_ref(data).cast::<u8>(), mem::size_of::<T>()) };
        self.adata
            .epic_call(&self.service, EPIC_SUBTYPE_WRAPPED_CALL, msg_bytes)
    }

    pub(super) fn epic_wrapped_call_ret<T>(&self, data: &T, ret_len: usize) -> Result<KVec<u8>> {
        // SAFETY: T is a plain packed firmware record.
        let msg_bytes =
            unsafe { slice::from_raw_parts(ptr::from_ref(data).cast::<u8>(), mem::size_of::<T>()) };
        let (retcode, ret) = self.adata.epic_call_ret(
            &self.service,
            EPIC_SUBTYPE_WRAPPED_CALL,
            msg_bytes,
            ret_len,
        )?;
        if retcode != 0 {
            dev_err!(
                self.dev,
                "audio wrapped call failed, return code {:#x}\n",
                retcode
            );
            return Err(EIO);
        }
        Ok(ret)
    }

    /// Attach an audio device.  The firmware keeps attachments for its
    /// lifetime (there is no detach in the protocol we know), so a reload of
    /// this module sees kIOReturnBusy for a device it attached earlier.
    pub(super) fn attach_device(&self, dev_id: u32, name: &str) -> Result<()> {
        let ret = self.epic_wrapped_call(&AudioAttachDevice::new(dev_id))?;
        match ret {
            0 | AUDIO_RET_BUSY => Ok(()),
            _ => {
                dev_err!(
                    self.dev,
                    "unable to attach {}, return code {:#x}\n",
                    name,
                    ret
                );
                Err(EIO)
            }
        }
    }

    pub(super) fn set_channel_control(&self) -> Result<()> {
        let ctl = ChannelControl {
            supported: 3,
            enabled: 3,
            history: 3,
        };
        let ret = self.epic_wrapped_call(&AudioSetDeviceProp::new(
            AUDIO_DEV_LPAI,
            PROP_CHANNEL_CONTROL,
            ctl,
        ))?;
        if ret != 0 {
            dev_err!(
                self.dev,
                "unable to set lpai channels, return code {:#x}\n",
                ret
            );
            return Err(EIO);
        }
        Ok(())
    }

    /// Reply layout after the retcode: u32 length, then the property bytes.
    fn get_prop(&self, modifier: u32, len: usize) -> Result<KVec<u8>> {
        let ret = self
            .epic_wrapped_call_ret(&AudioGetDeviceProp::new(AUDIO_DEV_LPAI, modifier), 4 + len)?;
        if ret.len() < 4 + len {
            dev_err!(
                self.dev,
                "lpai property {} reply too short ({})\n",
                modifier,
                ret.len()
            );
            return Err(EIO);
        }
        let reported = le_u32(&ret, 0)? as usize;
        if reported != len {
            dev_err!(
                self.dev,
                "lpai property {} length {} (expected {})\n",
                modifier,
                reported,
                len
            );
            return Err(EIO);
        }
        Ok(ret)
    }

    pub(super) fn read_geometry(&self) -> Result<()> {
        // 302: FourCC/pad, ring frames u64, report frames u64
        let geo = self.get_prop(PROP_RING_GEOMETRY, 24)?;
        let frames = le_u64(&geo, 12)?;
        let quantum = le_u64(&geo, 20)?;
        if frames == 0
            || frames > (RING_BYTES / LPAI_FRAME_BYTES) as u64
            || quantum == 0
            || quantum > frames
        {
            dev_err!(
                self.dev,
                "invalid lpai ring geometry: {} frames, {} per report\n",
                frames,
                quantum
            );
            return Err(EIO);
        }
        self.ring_bytes
            .store((frames as usize * LPAI_FRAME_BYTES) as u32, Relaxed);
        // 301: stream format, sample rate at +4
        let fmt = self.get_prop(PROP_STREAM_FORMAT, 16)?;
        let rate = le_u32(&fmt, 8)?;
        if rate != LPAI_RATE {
            dev_err!(self.dev, "unexpected lpai sample rate {}\n", rate);
            return Err(EIO);
        }
        dev_dbg!(
            self.dev,
            "lpai: {} Hz, ring {} frames, {} frames per report\n",
            rate,
            frames,
            quantum
        );
        Ok(())
    }

    pub(super) fn set_power(&self, state: u32) -> Result<()> {
        let sequence = self.sequence.fetch_add(1, Relaxed).wrapping_add(1);
        let req = PowerRequest::new(0, sequence, state, 1)?;
        let ret = self.epic_wrapped_call(&AudioSetDeviceProp::new(
            AUDIO_DEV_LPAI,
            PROP_POWER_REQUEST,
            req,
        ))?;
        if ret != 0 {
            dev_err!(
                self.dev,
                "lpai power request {:#x} rejected: {:#x}\n",
                state,
                ret
            );
            return Err(EIO);
        }
        let st = self.get_prop(PROP_POWER_STATE, 4)?;
        let now = le_u32(&st, 4)?;
        if now != state {
            dev_err!(
                self.dev,
                "lpai power state {:#x} after requesting {:#x}\n",
                now,
                state
            );
            return Err(EIO);
        }
        Ok(())
    }
}
