// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! GPU ring buffer channels
//!
//! The GPU firmware use a set of ring buffer channels to receive commands from the driver and send
//! it notifications and status messages.
//!
//! These ring buffers mostly follow uniform conventions, so they share the same base
//! implementation.

use crate::debug::*;
use crate::driver::{
    AsahiDevRef,
    AsahiDevice, //
};
use crate::fw::channels::*;
use crate::fw::initdata::{
    raw,
    ChannelRing, //
};
use crate::fw::types::*;
use crate::{
    buffer,
    event,
    gpu,
    mem,
    module_parameters,
    stats_raw::RawStatsSnapshot, //
};
use core::sync::atomic::Ordering;
use kernel::{
    prelude::*,
    sync::{
        Arc,
        SpinLock, //
    },
    time::{
        delay::fsleep,
        Delta,
        Instant,
        Monotonic, //
    },
};

pub(crate) use crate::fw::channels::PipeType;

#[derive(Default)]
struct PowerTransitionBatch {
    final_powered: Option<bool>,
}

impl PowerTransitionBatch {
    fn power_on(&mut self) {
        self.final_powered = Some(true);
    }

    fn power_off(&mut self) {
        self.final_powered = Some(false);
    }

    fn ends_powered_off(&self) -> bool {
        self.final_powered == Some(false)
    }
}

/// Maximum sub-channels supported by [`RxChannel`]'s fixed `rptr` array.
const MAX_RX_SUB_CHANNELS: usize = 6;

/// Maximum 8 ms wait iterations (~1 s) while waiting for space in a full TX ring.
const TX_FULL_MAX_WAIT_ITERS: usize = 125;

/// Validates ring entry count (`>= 2` and fits in `u32`) and computes `sub_channels * count`.
fn validate_ring_count(count: usize, sub_channels: usize) -> Result<(u32, usize)> {
    if count < 2 || sub_channels == 0 {
        return Err(EINVAL);
    }
    let count_u32 = u32::try_from(count).map_err(|_| EINVAL)?;
    let total = sub_channels.checked_mul(count).ok_or(EINVAL)?;
    Ok((count_u32, total))
}

/// Computes a bounded per-`poll()` message drain budget for a ring of `count` entries.
const fn rx_poll_budget(count: u32) -> usize {
    (count as usize).saturating_mul(2)
}

/// Drains up to `budget` messages via `pop`, returning `true` (`more_work`) if the
/// budget was exhausted while `has_pending()` still reports unread entries.
fn rx_poll_bounded<T>(
    ctx: &mut T,
    budget: usize,
    mut pop: impl FnMut(&mut T) -> bool,
    has_pending: impl FnOnce(&T) -> bool,
) -> bool {
    let mut drained = 0usize;
    while drained < budget {
        if !pop(ctx) {
            return false;
        }
        drained += 1;
    }
    has_pending(ctx)
}

/// Outcome of checking whether a TX ring slot is available for enqueueing.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
enum TxSlotReady {
    Ready(u32),
    InvalidRptr(u32),
    TimedOut(u32),
}

/// Checks firmware `rptr` and waits up to `max_waits` iterations if the TX ring is full.
fn tx_wait_for_slot(
    wptr: u32,
    count: u32,
    mut read_rptr: impl FnMut() -> u32,
    mut on_full: impl FnMut(u32, u32),
    mut wait_step: impl FnMut(),
    max_waits: usize,
) -> TxSlotReady {
    if count < 2 || wptr >= count {
        return TxSlotReady::InvalidRptr(read_rptr());
    }
    let next_wptr = (wptr + 1) % count;
    let mut rptr = read_rptr();
    if rptr >= count {
        return TxSlotReady::InvalidRptr(rptr);
    }
    if next_wptr == rptr {
        on_full(next_wptr, rptr);
        for _ in 0..max_waits {
            wait_step();
            rptr = read_rptr();
            if rptr >= count {
                return TxSlotReady::InvalidRptr(rptr);
            }
            if next_wptr != rptr {
                return TxSlotReady::Ready(next_wptr);
            }
        }
        return TxSlotReady::TimedOut(rptr);
    }
    TxSlotReady::Ready(next_wptr)
}

/// Validates firmware `rptr`, waits up to `max_waits` iterations if the TX ring is full,
/// and invokes `commit(slot, next_wptr)` and advances `*wptr` only when a slot is ready.
#[allow(clippy::too_many_arguments)]
fn tx_put_slot(
    wptr: &mut u32,
    count: u32,
    read_rptr: impl FnMut() -> u32,
    on_full: impl FnMut(u32, u32),
    wait_step: impl FnMut(),
    max_waits: usize,
    commit: impl FnOnce(u32, u32),
    on_invalid_rptr: impl FnOnce(u32),
    on_timeout: impl FnOnce(u32, u32),
) -> Result<u32> {
    let cur_wptr = *wptr;
    match tx_wait_for_slot(cur_wptr, count, read_rptr, on_full, wait_step, max_waits) {
        TxSlotReady::Ready(next_wptr) => {
            commit(cur_wptr, next_wptr);
            *wptr = next_wptr;
            Ok(next_wptr)
        }
        TxSlotReady::InvalidRptr(rptr) => {
            on_invalid_rptr(rptr);
            Err(EIO)
        }
        TxSlotReady::TimedOut(rptr) => {
            on_timeout(cur_wptr, rptr);
            Err(ETIMEDOUT)
        }
    }
}

/// Polls `read_rptr` until it matches `target_wptr` or `poll_step` returns `false`.
fn tx_wait_for_token(
    target_wptr: u32,
    count: u32,
    mut read_rptr: impl FnMut() -> u32,
    mut poll_step: impl FnMut() -> bool,
) -> Result {
    if count < 2 || target_wptr >= count {
        return Err(EINVAL);
    }
    loop {
        if read_rptr() == target_wptr {
            return Ok(());
        }
        if !poll_step() {
            return Err(ETIMEDOUT);
        }
    }
}

/// Copies one firmware log payload out of shared DMA memory by value.
fn copy_fwlog_payload(
    payloads: &[RawFwLogPayloadMsg],
    subchannel: usize,
    msg_index: u64,
    buf_size: usize,
) -> Option<RawFwLogPayloadMsg> {
    let msg_index = usize::try_from(msg_index).ok()?;
    if msg_index >= buf_size {
        return None;
    }
    let index = subchannel.checked_mul(buf_size)?.checked_add(msg_index)?;
    payloads.get(index).copied()
}

/// Extracts a NUL-terminated [`CStr`] from an owned local copy of a firmware log buffer.
fn fwlog_cstr(msg: &[u8]) -> Option<&CStr> {
    let end = msg.iter().position(|&r| r == 0)?;
    CStr::from_bytes_with_nul(&msg[..end + 1]).ok()
}

/// A receive (FW->driver) channel.
pub(crate) struct RxChannel<T: RxChannelState, U: Copy + Default>
where
    for<'a> <T as GpuStruct>::Raw<'a>: Debug + Default + Zeroable,
{
    ring: ChannelRing<T, U>,
    // FIXME: needs feature(generic_const_exprs)
    //rptr: [u32; T::SUB_CHANNELS],
    rptr: [u32; MAX_RX_SUB_CHANNELS],
    count: u32,
}

impl<T: RxChannelState, U: Copy + Default> RxChannel<T, U>
where
    for<'a> <T as GpuStruct>::Raw<'a>: Debug + Default + Zeroable,
{
    /// Allocates a new receive channel with a given message count.
    pub(crate) fn new(alloc: &mut gpu::KernelAllocators, count: usize) -> Result<RxChannel<T, U>> {
        if T::SUB_CHANNELS > MAX_RX_SUB_CHANNELS {
            return Err(EINVAL);
        }
        let (count_u32, total) = validate_ring_count(count, T::SUB_CHANNELS)?;
        Ok(RxChannel {
            ring: ChannelRing {
                state: alloc.shared.new_default()?,
                ring: alloc.shared.array_empty(total)?,
            },
            rptr: Default::default(),
            count: count_u32,
        })
    }

    /// Receives a message on the specified sub-channel index, optionally leaving in the ring
    /// buffer.
    ///
    /// Returns None if the channel is empty.
    fn get_or_peek(&mut self, index: usize, peek: bool) -> Option<U> {
        if index >= T::SUB_CHANNELS || index >= self.rptr.len() {
            return None;
        }
        self.ring.state.with(|raw, _inner| {
            let wptr = T::wptr(raw, index);
            let rptr = &mut self.rptr[index];
            if wptr >= self.count {
                // The firmware writes this pointer. One outside the ring never equals our read
                // pointer, so the receive loops would spin on stale entries forever: treat the
                // channel as empty instead.
                kernel::pr_err_once!(
                    "RxChannel: firmware write pointer {} outside the {}-entry ring\n",
                    wptr,
                    self.count
                );
                None
            } else if wptr == *rptr {
                None
            } else {
                let off = self.count as usize * index;
                let msg = self.ring.ring[off + *rptr as usize];
                if !peek {
                    *rptr = (*rptr + 1) % self.count;
                    T::set_rptr(raw, index, *rptr);
                }
                Some(msg)
            }
        })
    }

    /// Receives a message on the specified sub-channel index, and dequeues it from the ring buffer.
    ///
    /// Returns None if the channel is empty.
    pub(crate) fn get(&mut self, index: usize) -> Option<U> {
        self.get_or_peek(index, false)
    }

    /// Peeks a message on the specified sub-channel index, leaving it in the ring buffer.
    ///
    /// Returns None if the channel is empty.
    pub(crate) fn peek(&mut self, index: usize) -> Option<U> {
        self.get_or_peek(index, true)
    }

    /// Returns `true` when the specified sub-channel has a valid unread entry (`wptr != rptr`).
    pub(crate) fn has_pending(&self, index: usize) -> bool {
        if index >= T::SUB_CHANNELS || index >= self.rptr.len() {
            return false;
        }
        self.ring.state.with(|raw, _inner| {
            let wptr = T::wptr(raw, index);
            wptr < self.count && wptr != self.rptr[index]
        })
    }

    /// Resets host and shared ring cursors to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.rptr = Default::default();
        self.ring.state.with(|raw, _inner| T::reset(raw));
        mem::sync();
    }
}

/// A transmit (driver->FW) channel.
pub(crate) struct TxChannel<T: TxChannelState, U: Copy + Default>
where
    for<'a> <T as GpuStruct>::Raw<'a>: Debug + Default + Zeroable,
{
    ring: ChannelRing<T, U>,
    wptr: u32,
    count: u32,
}

impl<T: TxChannelState, U: Copy + Default> TxChannel<T, U>
where
    for<'a> <T as GpuStruct>::Raw<'a>: Debug + Default + Zeroable,
{
    /// Allocates a new cached transmit channel with a given message count.
    pub(crate) fn new(alloc: &mut gpu::KernelAllocators, count: usize) -> Result<TxChannel<T, U>> {
        let (count_u32, total) = validate_ring_count(count, 1)?;
        Ok(TxChannel {
            ring: ChannelRing {
                state: alloc.shared.new_default()?,
                ring: alloc.private.array_empty(total)?,
            },
            wptr: 0,
            count: count_u32,
        })
    }

    /// Allocates a new uncached transmit channel with a given message count.
    pub(crate) fn new_uncached(
        alloc: &mut gpu::KernelAllocators,
        count: usize,
    ) -> Result<TxChannel<T, U>> {
        let (count_u32, total) = validate_ring_count(count, 1)?;
        Ok(TxChannel {
            ring: ChannelRing {
                state: alloc.shared.new_default()?,
                ring: alloc.shared.array_empty(total)?,
            },
            wptr: 0,
            count: count_u32,
        })
    }

    /// Wait for space in the TX ring, invoke `before_publish` once a slot is guaranteed,
    /// write `msg` into the ring, and publish the updated write pointer.
    ///
    /// Returns the new write pointer token for [`Self::wait_for`], or an error if the
    /// firmware read pointer is out of range (`EIO`) or the ring stays full past the wait
    /// limit (`ETIMEDOUT`). On error, `before_publish` is not called, `msg` is not written,
    /// and `self.wptr` is left unchanged.
    pub(crate) fn put_with(&mut self, msg: &U, before_publish: impl FnOnce()) -> Result<u32> {
        self.ring.state.with(|raw, _inner| {
            tx_put_slot(
                &mut self.wptr,
                self.count,
                || T::rptr(raw),
                |next_wptr, rptr| {
                    pr_err!(
                        "TX ring buffer is full! Waiting... ({}, {})\n",
                        next_wptr,
                        rptr
                    );
                },
                || fsleep(Delta::from_millis(8)),
                TX_FULL_MAX_WAIT_ITERS,
                |slot, next_wptr| {
                    before_publish();
                    self.ring.ring[slot as usize] = *msg;
                    mem::sync();
                    T::set_wptr(raw, next_wptr);
                },
                |rptr| {
                    kernel::pr_err_once!(
                        "TxChannel: firmware read pointer {} outside the {}-entry ring; dropping message\n",
                        rptr,
                        self.count
                    );
                },
                |wptr, rptr| {
                    pr_err!(
                        "TxChannel: TX ring buffer timed out full (wptr {}, rptr {}); dropping message\n",
                        wptr,
                        rptr
                    );
                },
            )
        })
    }

    /// Send a message to the ring, returning a cookie with the ring buffer position.
    ///
    /// This will poll/block for a bounded period if the ring is full, which we don't really expect
    /// to happen. If firmware stalls or publishes an out-of-range read pointer, returns an error
    /// without advancing `wptr`.
    pub(crate) fn put(&mut self, msg: &U) -> Result<u32> {
        self.put_with(msg, || {})
    }

    /// Wait for a previously submitted message to be popped off of the ring by the GPU firmware.
    ///
    /// This busy-loops, and is intended to be used for rare cases when we need to block for
    /// completion of a cache management or invalidation operation synchronously (which
    /// the firmware normally completes fast enough not to be worth sleeping for).
    /// If the poll takes longer than 10ms, this switches to sleeping between polls.
    pub(crate) fn wait_for(&mut self, wptr: u32, timeout_ms: i64) -> Result {
        const MAX_FAST_POLL: i64 = 10;
        let start = Instant::<Monotonic>::now();
        let timeout_ms = timeout_ms.max(1);
        let timeout_fast = Delta::from_millis(timeout_ms.min(MAX_FAST_POLL));
        let timeout_slow = Delta::from_millis(timeout_ms);
        self.ring.state.with(|raw, _inner| {
            tx_wait_for_token(
                wptr,
                self.count,
                || T::rptr(raw),
                || {
                    let elapsed = start.elapsed();
                    if elapsed < timeout_fast {
                        mem::sync();
                        true
                    } else if elapsed < timeout_slow {
                        fsleep(Delta::from_millis(5));
                        mem::sync();
                        true
                    } else {
                        false
                    }
                },
            )
        })
    }

    /// Resets host and shared ring cursors to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.wptr = 0;
        self.ring.state.with(|raw, _inner| T::reset(raw));
        mem::sync();
    }
}

/// Device Control channel for global device management commands.
#[versions(AGX)]
pub(crate) struct DeviceControlChannel {
    dev: AsahiDevRef,
    ch: TxChannel<ChannelState, DeviceControlMsg::ver>,
}

#[versions(AGX)]
impl DeviceControlChannel::ver {
    const COMMAND_TIMEOUT_MS: i64 = 1000;

    /// Allocate a new Device Control channel.
    pub(crate) fn new(
        dev: AsahiDevice,
        alloc: &mut gpu::KernelAllocators,
    ) -> Result<DeviceControlChannel::ver> {
        Ok(DeviceControlChannel::ver {
            dev: dev.clone(),
            ch: TxChannel::<ChannelState, DeviceControlMsg::ver>::new(alloc, 0x100)?,
        })
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<ChannelState, DeviceControlMsg::ver> {
        self.ch.ring.to_raw()
    }

    /// Submits a Device Control command.
    pub(crate) fn send(&mut self, msg: &DeviceControlMsg::ver) -> Result<u32> {
        cls_dev_dbg!(DeviceControlCh, self.dev, "DeviceControl: {:?}\n", msg);
        self.ch.put(msg)
    }

    /// Waits for a previously submitted Device Control command to complete.
    pub(crate) fn wait_for(&mut self, wptr: u32) -> Result {
        self.ch.wait_for(wptr, Self::COMMAND_TIMEOUT_MS)
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

/// Pipe channel to submit WorkQueue execution requests.
#[versions(AGX)]
pub(crate) struct PipeChannel {
    dev: AsahiDevRef,
    ch: TxChannel<ChannelState, PipeMsg::ver>,
}

#[versions(AGX)]
impl PipeChannel::ver {
    /// Allocate a new Pipe submission channel.
    pub(crate) fn new(
        dev: AsahiDevice,
        alloc: &mut gpu::KernelAllocators,
    ) -> Result<PipeChannel::ver> {
        Ok(PipeChannel::ver {
            dev: dev.clone(),
            ch: TxChannel::<ChannelState, PipeMsg::ver>::new(alloc, 0x100)?,
        })
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<ChannelState, PipeMsg::ver> {
        self.ch.ring.to_raw()
    }

    /// Submits a Pipe kick command to the firmware, invoking `before_publish` once a TX
    /// ring slot is reserved and right before making `msg` visible to firmware.
    pub(crate) fn send(
        &mut self,
        msg: &PipeMsg::ver,
        before_publish: impl FnOnce(),
    ) -> Result {
        cls_dev_dbg!(PipeCh, self.dev, "Pipe: {:?}\n", msg);
        self.ch.put_with(msg, before_publish)?;
        Ok(())
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

/// Firmware Control channel, used for secure cache flush requests.
pub(crate) struct FwCtlChannel {
    dev: AsahiDevRef,
    ch: TxChannel<FwCtlChannelState, FwCtlMsg>,
}

impl FwCtlChannel {
    const COMMAND_TIMEOUT_MS: i64 = 1000;

    /// Allocate a new Firmware Control channel.
    pub(crate) fn new(dev: AsahiDevice, alloc: &mut gpu::KernelAllocators) -> Result<FwCtlChannel> {
        Ok(FwCtlChannel {
            dev: dev.clone(),
            ch: TxChannel::<FwCtlChannelState, FwCtlMsg>::new_uncached(alloc, 0x100)?,
        })
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<FwCtlChannelState, FwCtlMsg> {
        self.ch.ring.to_raw()
    }

    /// Submits a Firmware Control command to the firmware.
    pub(crate) fn send(&mut self, msg: &FwCtlMsg) -> Result<u32> {
        cls_dev_dbg!(FwCtlCh, self.dev, "FwCtl: {:?}\n", msg);
        self.ch.put(msg)
    }

    /// Waits for a previously submitted Firmware Control command to complete.
    pub(crate) fn wait_for(&mut self, wptr: u32) -> Result {
        self.ch.wait_for(wptr, Self::COMMAND_TIMEOUT_MS)
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

/// Event channel, used to notify the driver of command completions, GPU faults and errors, and
/// other events.
#[versions(AGX)]
pub(crate) struct EventChannel {
    dev: AsahiDevRef,
    ch: RxChannel<ChannelState, RawEventMsg>,
    ev_mgr: Arc<event::EventManager>,
    buf_mgr: buffer::BufferManager::ver,
    gpu: Option<Arc<dyn gpu::GpuManager>>,
}

#[versions(AGX)]
impl EventChannel::ver {
    /// Allocate a new Event channel.
    pub(crate) fn new(
        dev: AsahiDevice,
        alloc: &mut gpu::KernelAllocators,
        ev_mgr: Arc<event::EventManager>,
        buf_mgr: buffer::BufferManager::ver,
    ) -> Result<EventChannel::ver> {
        Ok(EventChannel::ver {
            dev: dev.clone(),
            ch: RxChannel::<ChannelState, RawEventMsg>::new(alloc, 0x100)?,
            ev_mgr,
            buf_mgr,
            gpu: None,
        })
    }

    /// Registers the managing `Gpu` instance that will handle events on this channel.
    pub(crate) fn set_manager(&mut self, gpu: Arc<dyn gpu::GpuManager>) {
        self.gpu = Some(gpu);
    }

    /// Clears the managing `Gpu` reference, breaking the strong `Arc` cycle on teardown.
    pub(crate) fn clear_manager(&mut self) {
        self.gpu = None;
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<ChannelState, RawEventMsg> {
        self.ch.ring.to_raw()
    }

    /// Polls for new Event messages on this ring.
    ///
    /// Returns `true` if the per-poll budget was reached with unread entries still
    /// pending in the ring (`rptr != wptr`) so the caller can re-queue RX work.
    pub(crate) fn poll(&mut self) -> bool {
        let budget = rx_poll_budget(self.ch.count);

        let more_work = rx_poll_bounded(
            self,
            budget,
            |this| {
                let Some(msg) = this.ch.get(0) else {
                    return false;
                };
                // SAFETY: The raw view is always valid for all bit patterns.
                let tag = unsafe { msg.raw.0 };
                match tag {
                    0..=EVENT_MAX => {
                        // SAFETY: Since we have checked the tag to be in range,
                        // accessing the enum view is valid.
                        let msg = unsafe { msg.msg };

                        cls_dev_dbg!(EventCh, this.dev, "Event: {:?}\n", msg);
                        match msg {
                            EventMsg::Fault => match this.gpu.as_ref() {
                                Some(gpu) => gpu.handle_fault(),
                                None => {
                                    dev_crit!(
                                        this.dev.as_ref(),
                                        "EventChannel: No GPU manager available!\n"
                                    )
                                }
                            },
                            EventMsg::Timeout {
                                counter,
                                unk_8,
                                event_slot,
                            } => match this.gpu.as_ref() {
                                Some(gpu) => gpu.handle_timeout(counter, event_slot, unk_8),
                                None => {
                                    dev_crit!(
                                        this.dev.as_ref(),
                                        "EventChannel: No GPU manager available!\n"
                                    )
                                }
                            },
                            EventMsg::Flag { firing, .. } => {
                                for (i, flags) in firing.iter().enumerate() {
                                    for j in 0..32 {
                                        if flags & (1u32 << j) != 0 {
                                            this.ev_mgr.signal((i * 32 + j) as u32);
                                        }
                                    }
                                }
                            }
                            EventMsg::GrowTVB {
                                vm_slot,
                                buffer_slot,
                                counter,
                            } => match this.gpu.as_ref() {
                                Some(gpu) => {
                                    this.buf_mgr.grow(buffer_slot);
                                    gpu.ack_grow(buffer_slot, vm_slot, counter);
                                }
                                None => {
                                    dev_crit!(
                                        this.dev.as_ref(),
                                        "EventChannel: No GPU manager available!\n"
                                    )
                                }
                            },
                            EventMsg::ChannelError {
                                error_type,
                                pipe_type,
                                event_slot,
                                event_value,
                            } => match this.gpu.as_ref() {
                                Some(gpu) => {
                                    let error_type = match error_type {
                                        0 => ChannelErrorType::MemoryError,
                                        1 => ChannelErrorType::DMKill,
                                        2 => ChannelErrorType::Aborted,
                                        3 => ChannelErrorType::Unk3,
                                        a => ChannelErrorType::Unknown(a),
                                    };
                                    gpu.handle_channel_error(
                                        error_type,
                                        pipe_type,
                                        event_slot,
                                        event_value,
                                    );
                                }
                                None => {
                                    dev_crit!(
                                        this.dev.as_ref(),
                                        "EventChannel: No GPU manager available!\n"
                                    )
                                }
                            },
                            msg => {
                                dev_crit!(
                                    this.dev.as_ref(),
                                    "Unknown event message: {:?}\n",
                                    msg
                                );
                            }
                        }
                    }
                    _ => {
                        // SAFETY: The raw view is always valid for all bit patterns.
                        dev_warn!(this.dev.as_ref(), "Unknown event message: {:?}\n", unsafe {
                            msg.raw
                        });
                    }
                }
                true
            },
            |this| this.ch.has_pending(0),
        );
        if more_work {
            kernel::pr_warn_once!("EventChannel: poll hit {}-message budget\n", budget);
        }
        more_work
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

/// Firmware Log channel. This one is pretty special, since it has 6 sub-channels (for different log
/// levels), and it also uses a side buffer to actually hold the log messages, only passing around
/// pointers in the main buffer.
pub(crate) struct FwLogChannel {
    dev: AsahiDevRef,
    ch: RxChannel<FwLogChannelState, RawFwLogMsg>,
    payload_buf: GpuArray<RawFwLogPayloadMsg>,
}

impl FwLogChannel {
    const RING_SIZE: usize = 0x100;
    const BUF_SIZE: usize = 0x100;

    /// Allocate a new Firmware Log channel.
    pub(crate) fn new(dev: AsahiDevice, alloc: &mut gpu::KernelAllocators) -> Result<FwLogChannel> {
        Ok(FwLogChannel {
            dev: dev.clone(),
            ch: RxChannel::<FwLogChannelState, RawFwLogMsg>::new(alloc, Self::RING_SIZE)?,
            payload_buf: alloc
                .shared
                .array_empty(Self::BUF_SIZE * FwLogChannelState::SUB_CHANNELS)?,
        })
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<FwLogChannelState, RawFwLogMsg> {
        self.ch.ring.to_raw()
    }

    /// Returns the GPU pointers to the firmware log payload buffer.
    pub(crate) fn get_buf(&self) -> GpuWeakPointer<[RawFwLogPayloadMsg]> {
        self.payload_buf.weak_pointer()
    }

    /// Polls for new log messages on all sub-rings.
    ///
    /// Returns `true` if any sub-channel reached its per-poll budget with unread
    /// entries still pending (`rptr != wptr`).
    pub(crate) fn poll(&mut self) -> bool {
        let budget = rx_poll_budget(self.ch.count);
        let mut more_work = false;

        for i in 0..FwLogChannelState::SUB_CHANNELS {
            let sub_more = rx_poll_bounded(
                self,
                budget,
                |this| {
                    let Some(msg) = this.ch.peek(i) else {
                        return false;
                    };
                    cls_dev_dbg!(FwLogCh, this.dev, "FwLog{}: {:?}\n", i, msg);
                    if msg.msg_type != 2 {
                        dev_warn!(this.dev.as_ref(), "Unknown FWLog{} message: {:?}\n", i, msg);
                        this.ch.get(i);
                        return true;
                    }
                    let Some(payload) = copy_fwlog_payload(
                        this.payload_buf.as_slice(),
                        i,
                        msg.msg_index.0,
                        Self::BUF_SIZE,
                    ) else {
                        dev_warn!(
                            this.dev.as_ref(),
                            "FWLog{} message index out of bounds: {:?}\n",
                            i,
                            msg
                        );
                        this.ch.get(i);
                        return true;
                    };
                    if payload.msg_type != 3 {
                        dev_warn!(
                            this.dev.as_ref(),
                            "Unknown FWLog{} payload: {:?}\n",
                            i,
                            payload
                        );
                        this.ch.get(i);
                        return true;
                    }
                    let Some(msg) = fwlog_cstr(&*payload.msg) else {
                        dev_warn!(
                            this.dev.as_ref(),
                            "FWLog{} payload not NUL-terminated: {:?}\n",
                            i,
                            payload
                        );
                        this.ch.get(i);
                        return true;
                    };
                    match i {
                        0 => dev_dbg!(this.dev.as_ref(), "FWLog: {}\n", msg),
                        1 => dev_info!(this.dev.as_ref(), "FWLog: {}\n", msg),
                        2 => dev_notice!(this.dev.as_ref(), "FWLog: {}\n", msg),
                        3 => dev_warn!(this.dev.as_ref(), "FWLog: {}\n", msg),
                        4 => dev_err!(this.dev.as_ref(), "FWLog: {}\n", msg),
                        5 => dev_crit!(this.dev.as_ref(), "FWLog: {}\n", msg),
                        _ => (),
                    };
                    this.ch.get(i);
                    true
                },
                |this| this.ch.has_pending(i),
            );
            if sub_more {
                kernel::pr_warn_once!(
                    "FwLogChannel: sub-channel {} hit {}-message poll budget\n",
                    i,
                    budget
                );
                more_work = true;
            }
        }
        more_work
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

pub(crate) struct KTraceChannel {
    dev: AsahiDevRef,
    ch: RxChannel<ChannelState, RawKTraceMsg>,
}

/// KTrace channel, used to receive detailed execution trace markers from the firmware.
/// We currently disable this in initdata, so no messages are expected here at this time.
impl KTraceChannel {
    /// Allocate a new KTrace channel.
    pub(crate) fn new(
        dev: AsahiDevice,
        alloc: &mut gpu::KernelAllocators,
    ) -> Result<KTraceChannel> {
        Ok(KTraceChannel {
            dev: dev.clone(),
            ch: RxChannel::<ChannelState, RawKTraceMsg>::new(alloc, 0x200)?,
        })
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<ChannelState, RawKTraceMsg> {
        self.ch.ring.to_raw()
    }

    /// Polls for new KTrace messages on this ring.
    ///
    /// Returns `true` if the per-poll budget was reached with unread entries still
    /// pending in the ring (`rptr != wptr`).
    pub(crate) fn poll(&mut self) -> bool {
        let budget = rx_poll_budget(self.ch.count);

        let more_work = rx_poll_bounded(
            self,
            budget,
            |this| {
                let Some(msg) = this.ch.get(0) else {
                    return false;
                };
                cls_dev_dbg!(KTraceCh, this.dev, "KTrace: {:?}\n", msg);
                true
            },
            |this| this.ch.has_pending(0),
        );
        if more_work {
            kernel::pr_warn_once!("KTraceChannel: poll hit {}-message budget\n", budget);
        }
        more_work
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

/// Statistics channel, reporting power-related statistics to the driver.
/// Debug-logs the messages and, when the `stats_export` module parameter
/// is enabled, also updates the shared `StatsSnapshot` exported via
/// `/sys/class/drm/card*/device/agx_stats`.
#[versions(AGX)]
pub(crate) struct StatsChannel {
    dev: AsahiDevRef,
    ch: RxChannel<ChannelState, RawStatsMsg::ver>,
    snap: Arc<crate::stats::StatsSnapshot>,
    /// Last raw sample of every statistics kind, shared with the export
    /// through `crate::stats_raw`.
    raw: Arc<SpinLock<RawStatsSnapshot>>,
    /// Utilization-weighted `busy_ns` integration across `Utilization`
    /// windows. All stats timestamps run on the chip base clock
    /// (`HwConfig::base_clock_hz`, 24 MHz on every supported SoC), not
    /// nanoseconds.
    busy: crate::stats_busy::BusyIntegrator,
    gpu: Option<Arc<dyn gpu::GpuManager>>,
}

#[versions(AGX)]
impl StatsChannel::ver {
    /// Allocate a new Statistics channel.
    pub(crate) fn new(
        dev: AsahiDevice,
        alloc: &mut gpu::KernelAllocators,
        snap: Arc<crate::stats::StatsSnapshot>,
        raw: Arc<SpinLock<RawStatsSnapshot>>,
        ts_hz: u64,
    ) -> Result<StatsChannel::ver> {
        Ok(StatsChannel::ver {
            dev: dev.clone(),
            ch: RxChannel::<ChannelState, RawStatsMsg::ver>::new(alloc, 0x100)?,
            snap,
            raw,
            busy: crate::stats_busy::BusyIntegrator::new(ts_hz),
            gpu: None,
        })
    }

    /// Registers the manager that owns firmware objects retired by power events.
    pub(crate) fn set_manager(&mut self, gpu: Arc<dyn gpu::GpuManager>) {
        self.gpu = Some(gpu);
    }

    /// Clears the managing `Gpu` reference, breaking the strong `Arc` cycle on teardown.
    pub(crate) fn clear_manager(&mut self) {
        self.gpu = None;
    }

    /// Returns the raw `ChannelRing` structure to pass to firmware.
    pub(crate) fn to_raw(&self) -> raw::ChannelRing<ChannelState, RawStatsMsg::ver> {
        self.ch.ring.to_raw()
    }

    /// Polls for new statistics messages on this ring.
    ///
    /// Returns `true` if the per-poll budget was reached with unread entries still
    /// pending in the ring (`rptr != wptr`).
    pub(crate) fn poll(&mut self) -> bool {
        let mut power = PowerTransitionBatch::default();
        let budget = rx_poll_budget(self.ch.count);

        let mut ctx = (&mut *self, &mut power);
        let more_work = rx_poll_bounded(
            &mut ctx,
            budget,
            |(this, power)| {
                let Some(msg) = this.ch.get(0) else {
                    return false;
                };
                // SAFETY: The raw view is always valid for all bit patterns.
                let tag = unsafe { msg.raw.0 };
                match tag {
                    0..=STATS_MAX::ver => {
                        // SAFETY: Since we have checked the tag to be in range,
                        // accessing the enum view is valid.
                        let msg = unsafe { msg.msg };
                        cls_dev_dbg!(StatsCh, this.dev, "Stats: {:?}\n", msg);
                        this.record_raw(&msg);

                        let export = module_parameters::stats_export.value() != 0;
                        match &msg {
                            StatsMsg::ver::Utilization {
                                timestamp,
                                util1,
                                util2,
                                util3,
                                util4,
                            } => {
                                let util = [*util1, *util2, *util3, *util4]
                                    .into_iter()
                                    .max()
                                    .unwrap_or(0)
                                    .min(100);
                                if let Some(gpu) = this.gpu.as_ref() {
                                    gpu.cooling_note_util(util);
                                }
                                #[cfg(CONFIG_APPLE_PMP_REPORT)]
                                let (start, hz) = this.busy.window_clock(timestamp.0);
                                let busy = this.busy.utilization(timestamp.0, util);
                                // SAFETY: both inputs describe the same completed window.
                                #[cfg(CONFIG_APPLE_PMP_REPORT)]
                                unsafe {
                                    kernel::bindings::apple_pmp_floor_gpu_account(
                                        start, timestamp.0, hz, busy, util,
                                    )
                                };
                                if export {
                                    this.snap.util1.store(*util1, Ordering::Relaxed);
                                    this.snap.util2.store(*util2, Ordering::Relaxed);
                                    this.snap.util3.store(*util3, Ordering::Relaxed);
                                    this.snap.util4.store(*util4, Ordering::Relaxed);
                                    if busy != 0 {
                                        this.snap.busy_ns.fetch_add(busy, Ordering::Relaxed);
                                    }
                                }
                            }
                            StatsMsg::ver::PowerState { pstate, .. } => {
                                if let Some(gpu) = this.gpu.as_ref() {
                                    gpu.cooling_note_pstate(*pstate);
                                }
                            }
                            StatsMsg::ver::PowerOn { .. } | StatsMsg::ver::PowerOff { .. } => {
                                if matches!(&msg, StatsMsg::ver::PowerOn { .. }) {
                                    power.power_on();
                                } else {
                                    power.power_off();
                                }
                                this.busy.power_changed();
                                // SAFETY: a power transition closes the previous window.
                                #[cfg(CONFIG_APPLE_PMP_REPORT)]
                                unsafe {
                                    kernel::bindings::apple_pmp_floor_gpu_account(0, 0, 0, 0, 0)
                                };
                            }
                            _ => {}
                        }

                        if export {
                            match &msg {
                                StatsMsg::ver::PowerState { pstate, .. } => {
                                    this.snap.pstate.store(*pstate, Ordering::Relaxed);
                                }
                                StatsMsg::ver::AvgPower { avg_power, .. } => {
                                    this.snap.avg_power_mw.store(*avg_power, Ordering::Relaxed);
                                }
                                StatsMsg::ver::Temperature {
                                    raw_value, scale, ..
                                } => {
                                    this.snap
                                        .temperature_raw
                                        .store(*raw_value, Ordering::Relaxed);
                                    this.snap.temperature_scale.store(*scale, Ordering::Relaxed);
                                }
                                _ => {}
                            }
                        }
                    }
                    _ => {
                        // SAFETY: The raw view is always valid for all bit patterns.
                        pr_warn!("Unknown stats message: {:?}\n", unsafe { msg.raw });
                    }
                }
                true
            },
            |(this, _)| this.ch.has_pending(0),
        );
        if more_work {
            kernel::pr_warn_once!("StatsChannel: poll hit {}-message budget\n", budget);
        }

        // Only the final transition in this batch is a release boundary. In
        // particular, an old PowerOff followed by PowerOn must not release
        // objects retired while the GPU is live again.
        if power.ends_powered_off() {
            match self.gpu.as_ref() {
                Some(gpu) => gpu.fw_power_off(),
                None => dev_crit!(
                    self.dev.as_ref(),
                    "StatsChannel: No GPU manager available!\n"
                ),
            }
        }
        more_work
    }

    /// Record one statistics message in the raw per-device snapshot.
    ///
    /// The firmware words are stored exactly as they arrived: no unit is
    /// assumed, nothing is scaled and no metric is derived from them.
    fn record_raw(&mut self, msg: &StatsMsg::ver) {
        let stamp = crate::stats_raw::monotonic_ns();
        let mut snap = self.raw.lock();
        snap.note_message();
        match msg {
            StatsMsg::ver::Power { power, .. } => snap.set_power(power.0, stamp),
            StatsMsg::ver::PowerOn { off_time, .. } => snap.set_power_on(off_time.0, stamp),
            StatsMsg::ver::PowerOff { on_time, .. } => snap.set_power_off(on_time.0, stamp),
            StatsMsg::ver::Utilization {
                timestamp,
                util1,
                util2,
                util3,
                util4,
            } => snap.set_utilization(timestamp.0, [*util1, *util2, *util3, *util4], stamp),
            StatsMsg::ver::AvgPower {
                active_cs,
                unk2,
                unk3,
                unk4,
                avg_power,
            } => snap.set_avg_power(active_cs.0, [*unk2, *unk3, *unk4], *avg_power, stamp),
            StatsMsg::ver::Temperature {
                raw_value,
                scale,
                tmin,
                tmax,
                ..
            } => snap.set_temperature(*raw_value, *scale, *tmin, *tmax, stamp),
            StatsMsg::ver::PowerState {
                timestamp,
                last_busy_ts,
                active,
                poweroff,
                unk1,
                pstate,
                unk2,
                unk3,
            } => snap.set_power_state(
                timestamp.0,
                last_busy_ts.0,
                *active,
                *poweroff,
                *unk1,
                *pstate,
                *unk2,
                *unk3,
                stamp,
            ),
            StatsMsg::ver::FwBusy { timestamp, busy } => {
                snap.set_fw_busy(timestamp.0, *busy, stamp)
            }
            StatsMsg::ver::PState {
                ps_min,
                unk1,
                ps_max,
                unk2,
                ..
            } => snap.set_pstate(*ps_min, *unk1, *ps_max, *unk2, stamp),
            StatsMsg::ver::TempSensor {
                sensor_id,
                raw_value,
                scale,
                tmin,
                tmax,
                ..
            } => snap.set_temp_sensor(*sensor_id, *raw_value, *scale, *tmin, *tmax, stamp),
            // The remaining tags are not decoded by the driver.
            _ => {}
        }
    }

    /// Resets channel pointers to 0 before a cold firmware restart.
    pub(crate) fn reset(&mut self) {
        self.ch.reset();
    }
}

#[kunit_tests(asahi_agx_context_release)]
mod tests {
    use super::{
        copy_fwlog_payload,
        fwlog_cstr,
        rx_poll_bounded,
        rx_poll_budget,
        tx_put_slot,
        tx_wait_for_slot,
        tx_wait_for_token,
        validate_ring_count,
        PowerTransitionBatch,
        TxSlotReady, //
    };
    use crate::fw::channels::RawFwLogPayloadMsg;
    use kernel::prelude::*;

    #[test]
    fn power_off_is_release_boundary() {
        let mut batch = PowerTransitionBatch::default();
        batch.power_off();
        assert!(batch.ends_powered_off());
    }

    #[test]
    fn later_power_on_cancels_release() {
        let mut batch = PowerTransitionBatch::default();
        batch.power_off();
        batch.power_on();
        assert!(!batch.ends_powered_off());
    }

    #[test]
    fn final_power_off_wins() {
        let mut batch = PowerTransitionBatch::default();
        batch.power_on();
        batch.power_off();
        assert!(batch.ends_powered_off());
    }

    #[test]
    fn validate_ring_count_rejects_zero_one_and_overflow() {
        assert_eq!(validate_ring_count(0, 1).err(), Some(EINVAL));
        assert_eq!(validate_ring_count(1, 1).err(), Some(EINVAL));
        assert_eq!(validate_ring_count(0x100, 0).err(), Some(EINVAL));
        assert_eq!(validate_ring_count(u32::MAX as usize + 1, 1).err(), Some(EINVAL));
        assert_eq!(validate_ring_count(usize::MAX, 2).err(), Some(EINVAL));
        assert_eq!(validate_ring_count(2, 1).ok(), Some((2, 2)));
        assert_eq!(validate_ring_count(0x100, 6).ok(), Some((0x100, 0x600)));
    }

    #[test]
    fn fwlog_payload_snapshot_is_isolated_and_bounds_checked() {
        let mut backing = [RawFwLogPayloadMsg::default(); 4];
        backing[2].msg_type = 3;
        (*backing[2].msg)[..5].copy_from_slice(b"hello");
        backing[2].msg[5] = 0;

        // Out-of-bounds index or subchannel must fail cleanly.
        assert!(copy_fwlog_payload(&backing, 0, 2, 2).is_none());
        assert!(copy_fwlog_payload(&backing, 2, 0, 2).is_none());
        assert!(copy_fwlog_payload(&backing, 0, u64::MAX, 2).is_none());

        // Copy by value out of DMA backing, then overwrite DMA NUL terminator.
        let snap = copy_fwlog_payload(&backing, 1, 0, 2).expect("valid slot");
        (*backing[2].msg)[..16].fill(b'X');

        assert_eq!(snap.msg_type, 3);
        let parsed = fwlog_cstr(&*snap.msg).expect("NUL-terminated copy");
        assert_eq!(parsed.to_bytes(), b"hello");

        // Unterminated payload must return None instead of reading out of bounds.
        let unterminated = [b'A'; 8];
        assert!(fwlog_cstr(&unterminated).is_none());
    }

    #[test]
    fn tx_wait_for_slot_guards_rptr_and_bounds_full_wait() {
        // Immediate available slot advances wptr modulo count.
        let mut waits = 0usize;
        assert_eq!(
            tx_wait_for_slot(3, 4, || 1, |_, _| {}, || waits += 1, 10),
            TxSlotReady::Ready(0)
        );
        assert_eq!(waits, 0);

        // Out-of-range firmware rptr fails immediately without waiting.
        assert_eq!(
            tx_wait_for_slot(1, 4, || 4, |_, _| {}, || waits += 1, 10),
            TxSlotReady::InvalidRptr(4)
        );
        assert_eq!(waits, 0);

        // Permanently full ring stops after max_waits iterations.
        let mut full_notified = 0usize;
        assert_eq!(
            tx_wait_for_slot(
                3,
                4,
                || 0,
                |_, _| full_notified += 1,
                || waits += 1,
                5
            ),
            TxSlotReady::TimedOut(0)
        );
        assert_eq!(full_notified, 1);
        assert_eq!(waits, 5);

        // Ring that frees up on wait 3 succeeds cleanly.
        let mut polls = 0usize;
        waits = 0;
        assert_eq!(
            tx_wait_for_slot(
                3,
                4,
                || {
                    polls += 1;
                    if polls < 4 { 0 } else { 1 }
                },
                |_, _| {},
                || waits += 1,
                10
            ),
            TxSlotReady::Ready(0)
        );
        assert_eq!(waits, 3);

        // Firmware corrupting rptr mid-wait aborts with InvalidRptr.
        polls = 0;
        waits = 0;
        assert_eq!(
            tx_wait_for_slot(
                3,
                4,
                || {
                    polls += 1;
                    if polls < 3 { 0 } else { 99 }
                },
                |_, _| {},
                || waits += 1,
                10
            ),
            TxSlotReady::InvalidRptr(99)
        );
        assert_eq!(waits, 2);
    }

    #[test]
    fn rx_poll_budget_bounds_drain_loop() {
        assert_eq!(rx_poll_budget(0x100), 0x200);
        assert_eq!(rx_poll_budget(0x200), 0x400);
        assert!(rx_poll_budget(u32::MAX) > 0);
    }

    #[test]
    fn rx_poll_bounded_signals_more_work_and_drains_burst_across_polls() {
        struct SimRing {
            count: u32,
            rptr: u32,
            wptr: u32,
            produced: usize,
            total_burst: usize,
            consumed: usize,
        }

        let count = 0x100u32;
        let budget = rx_poll_budget(count);
        assert_eq!(budget, 512);

        // Legitimate burst of 600 messages on a 256-entry ring where firmware
        // keeps advancing wptr while the CPU drains and coalesces doorbells.
        let mut ring = SimRing {
            count,
            rptr: 0,
            wptr: 100,
            produced: 100,
            total_burst: 600,
            consumed: 0,
        };

        let more1 = rx_poll_bounded(
            &mut ring,
            budget,
            |r| {
                if r.wptr >= r.count || r.wptr == r.rptr {
                    return false;
                }
                r.rptr = (r.rptr + 1) % r.count;
                r.consumed += 1;
                if r.produced < r.total_burst {
                    r.wptr = (r.wptr + 1) % r.count;
                    r.produced += 1;
                }
                true
            },
            |r| r.wptr < r.count && r.wptr != r.rptr,
        );
        assert!(more1);
        assert_eq!(ring.consumed, 512);
        assert_ne!(ring.rptr, ring.wptr);

        // Continuation poll drains the remaining 88 messages without stranding them.
        let more2 = rx_poll_bounded(
            &mut ring,
            budget,
            |r| {
                if r.wptr >= r.count || r.wptr == r.rptr {
                    return false;
                }
                r.rptr = (r.rptr + 1) % r.count;
                r.consumed += 1;
                true
            },
            |r| r.wptr < r.count && r.wptr != r.rptr,
        );
        assert!(!more2);
        assert_eq!(ring.consumed, ring.total_burst);
        assert_eq!(ring.rptr, ring.wptr);

        // Exact budget-sized burst empties the ring and reports no more_work.
        let mut remaining = budget;
        let exact = rx_poll_bounded(
            &mut remaining,
            budget,
            |rem| {
                if *rem == 0 {
                    return false;
                }
                *rem -= 1;
                true
            },
            |rem| *rem > 0,
        );
        assert!(!exact);
        assert_eq!(remaining, 0);

        // Out-of-range firmware wptr after budget hit must not report more_work.
        let mut bad_wptr = count;
        let corrupt = rx_poll_bounded(&mut bad_wptr, budget, |_| true, |w| *w < count && *w != 0);
        assert!(!corrupt);
    }

    #[test]
    fn tx_dropped_send_followed_by_ring_drain_does_not_succeed() {
        // Full 4-entry TX ring: wptr = 3, rptr = 0 ((wptr + 1) % 4 == rptr).
        let mut ring = [0u32; 4];
        ring[0] = 0x10;
        ring[1] = 0x20;
        ring[2] = 0x30;
        let mut wptr = 3u32;
        let mut shared_wptr = 3u32;
        let mut rptr = 0u32;
        let mut waited_on_token = false;

        // Enqueue while the ring stays full: must fail with ETIMEDOUT and leave
        // the ring entry and write pointers unchanged.
        let put_res = tx_put_slot(
            &mut wptr,
            4,
            || rptr,
            |_, _| {},
            || {},
            5,
            |slot, next| {
                ring[slot as usize] = 0x40;
                shared_wptr = next;
            },
            |_| {},
            |_, _| {},
        );
        assert_eq!(put_res.err(), Some(ETIMEDOUT));
        assert_eq!(wptr, 3);
        assert_eq!(shared_wptr, 3);
        assert_eq!(ring[3], 0);

        // Firmware drains all prior entries so rptr catches up to the old wptr (3).
        rptr = 3;

        // Propagating the send error must not treat draining prior entries as
        // completion of the dropped message.
        let wait_res = put_res.and_then(|token| {
            waited_on_token = true;
            tx_wait_for_token(token, 4, || rptr, || false)
        });
        assert_eq!(wait_res.err(), Some(ETIMEDOUT));
        assert!(!waited_on_token);

        // Out-of-range firmware rptr must fail with EIO and still not report Ok
        // even if rptr later matches the unchanged wptr.
        rptr = 4;
        let oob_res = tx_put_slot(
            &mut wptr,
            4,
            || rptr,
            |_, _| {},
            || {},
            5,
            |slot, next| {
                ring[slot as usize] = 0x50;
                shared_wptr = next;
            },
            |_| {},
            |_, _| {},
        );
        assert_eq!(oob_res.err(), Some(EIO));
        assert_eq!(wptr, 3);
        assert_eq!(shared_wptr, 3);
        assert_eq!(ring[3], 0);

        rptr = 3;
        let oob_wait = oob_res.and_then(|token| {
            waited_on_token = true;
            tx_wait_for_token(token, 4, || rptr, || false)
        });
        assert_eq!(oob_wait.err(), Some(EIO));
        assert!(!waited_on_token);

        // Out-of-range wait target is rejected immediately.
        assert_eq!(
            tx_wait_for_token(4, 4, || rptr, || false).err(),
            Some(EINVAL)
        );

        // Once the drained ring actually has space (rptr == 3, wptr == 3), a new
        // message enqueues at slot 3, advances wptr to 0, and wait succeeds only
        // after firmware pops slot 3 and advances rptr to 0.
        let ok_token = tx_put_slot(
            &mut wptr,
            4,
            || rptr,
            |_, _| {},
            || {},
            5,
            |slot, next| {
                ring[slot as usize] = 0x60;
                shared_wptr = next;
            },
            |_| {},
            |_, _| {},
        )
        .expect("drained ring has space");
        assert_eq!(ok_token, 0);
        assert_eq!(wptr, 0);
        assert_eq!(shared_wptr, 0);
        assert_eq!(ring[3], 0x60);

        assert_eq!(
            tx_wait_for_token(ok_token, 4, || rptr, || false).err(),
            Some(ETIMEDOUT)
        );
        rptr = 0;
        assert!(tx_wait_for_token(ok_token, 4, || rptr, || false).is_ok());
    }
}
