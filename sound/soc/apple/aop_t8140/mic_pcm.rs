// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple T8140 AOP microphone card PCMs (`lpai` source ring and `hpai` ADMAC).
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

use core::{
    ptr,
    slice, //
};

use crate::aop_spkr::dmaengine_hw;
use kernel::{
    bindings,
    prelude::*,
    soc::apple::aop::{
        ReportListener,
        SourceRing, //
    },
    sync::{
        atomic::{
            Acquire,
            Relaxed,
            Release, //
        },
        Arc,
        ArcBorrow, //
    },
    types::ForeignOwnable,
    workqueue, //
};

use super::{
    power::{close_pcm_chan_and_suspend, release_dma_chan_and_suspend},
    protocol::{
        producer_cursor_matches, producer_position, ProducerReportError, HPAI_CHANNELS, HPAI_RATE,
        LPAI_CHANNELS, LPAI_FRAME_BYTES, LPAI_PERIODS_MAX, LPAI_PERIOD_BYTES, LPAI_RATE,
    },
    SndSocT8140AopData, HPAI_START_WORK,
};

/// The low-power microphone stream, guarded by a spinlock that is never taken
/// with the ALSA stream lock held (trigger only touches the atomic run
/// flag), so the report path may call snd_pcm_period_elapsed() while holding
/// it and close cannot free the substream under a report.
pub(super) struct StreamState {
    pub(super) substream: *mut bindings::snd_pcm_substream,
    /// absolute producer byte count already copied into the ALSA buffer
    pub(super) copied: Option<u64>,
    pub(super) hw_ptr_bytes: usize,
    pub(super) period_acc: usize,
    pub(super) buffer_bytes: usize,
}

// SAFETY: the raw substream pointer is only dereferenced under the spinlock
// that holds this state, and only while ALSA keeps the substream alive: open
// sets it and close clears it under the same lock.
unsafe impl Send for StreamState {}

/// Copy `len` bytes from the source ring (absolute producer offset `from`)
/// into the ALSA buffer at `hw_ptr`, both wrapping.  Only spans the firmware
/// has announced through a producer report are copied, so the producer is
/// past them; `ring_bytes` is the geometry the firmware reported and never
/// exceeds the ring, so `read()` cannot fail on range.
fn copy_span(
    ring: &SourceRing,
    dma_area: *mut u8,
    buffer_bytes: usize,
    ring_bytes: usize,
    from: u64,
    len: usize,
    hw_ptr: usize,
) -> Result<usize> {
    let mut src = (from % ring_bytes as u64) as usize;
    let mut dst = hw_ptr;
    let mut left = len;
    while left > 0 {
        let n = left.min(ring_bytes - src).min(buffer_bytes - dst);
        // SAFETY: dst + n <= buffer_bytes, and the ALSA buffer stays mapped
        // while the substream is set in the stream state, whose lock the
        // caller holds.
        let span = unsafe { slice::from_raw_parts_mut(dma_area.add(dst), n) };
        ring.read(src, span)?;
        src = (src + n) % ring_bytes;
        dst = (dst + n) % buffer_bytes;
        left -= n;
    }
    Ok(dst)
}

impl ReportListener for SndSocT8140AopData {
    fn process_report(&self, _subtype: u16, report: &[u8]) -> Result<()> {
        let (absolute, cursor) = match producer_position(report) {
            Ok(position) => position,
            Err(ProducerReportError::Short) => {
                if !self.report_warnings[0].xchg(true, Relaxed) {
                    dev_warn!(
                        self.dev,
                        "short lpai producer report ({} bytes)\n",
                        report.len()
                    );
                }
                return Ok(());
            }
            Err(ProducerReportError::Overflow) => {
                if !self.report_warnings[1].xchg(true, Relaxed) {
                    dev_warn!(self.dev, "overflowing lpai producer counter\n");
                }
                return Ok(());
            }
        };
        let frames = absolute / LPAI_FRAME_BYTES as u64;
        if !self.reported.xchg(true, Relaxed) {
            self.first_report.complete();
        }
        let ring_bytes = self.ring_bytes.load(Relaxed) as usize;
        if !producer_cursor_matches(absolute, cursor, ring_bytes) {
            if !self.report_warnings[2].xchg(true, Relaxed) {
                dev_warn!(
                    self.dev,
                    "inconsistent lpai report: frames {} cursor {:#x}\n",
                    frames,
                    cursor
                );
            }
            return Ok(());
        }

        let mut st = self.stream.lock();
        if !self.running.load(Relaxed) || st.substream.is_null() {
            return Ok(());
        }
        let copied = match st.copied {
            Some(c) => c,
            None => {
                // start at a completed producer position, not at ring zero
                st.copied = Some(absolute);
                return Ok(());
            }
        };
        if absolute < copied {
            if !self.report_warnings[3].xchg(true, Relaxed) {
                dev_warn!(self.dev, "lpai producer moved backwards\n");
            }
            st.copied = Some(absolute);
            return Ok(());
        }
        let delta = (absolute - copied) as usize;
        if delta >= ring_bytes {
            st.copied = Some(absolute);
            if !self.report_warnings[4].xchg(true, Relaxed) {
                dev_warn!(self.dev, "lpai source overrun ({} bytes)\n", delta);
            }
            return Ok(());
        }
        if delta == 0 {
            return Ok(());
        }
        // SAFETY: the substream is registered in the stream state, which
        // close clears under this lock, so it is live; its runtime and DMA
        // buffer exist between hw_params and hw_free, which bracket prepare
        // (where `buffer_bytes` was taken) and every triggered state.
        let dma_area = unsafe { (*(*st.substream).runtime).dma_area };
        let buffer_bytes = st.buffer_bytes;
        let new_ptr = copy_span(
            &self.ring,
            dma_area,
            buffer_bytes,
            ring_bytes,
            copied,
            delta,
            st.hw_ptr_bytes,
        )?;
        st.hw_ptr_bytes = new_ptr;
        st.copied = Some(absolute);
        st.period_acc += delta;
        self.hw_ptr_frames
            .store((new_ptr / LPAI_FRAME_BYTES) as u32, Release);
        if st.period_acc >= LPAI_PERIOD_BYTES {
            st.period_acc %= LPAI_PERIOD_BYTES;
            // SAFETY: the substream is valid while it is registered in
            // the stream state, which close clears under this lock.
            unsafe { bindings::snd_pcm_period_elapsed(st.substream) };
        }
        Ok(())
    }
}

// ---- the driver's own card: the microphone array (PCM 0) and the
// low-power microphone (PCM 1) ----

/// The driver data behind one of this card's PCMs.
///
/// # Safety
///
/// `substream` must be a live substream of a PCM whose private data is the
/// `Arc` handed to ALSA at probe (released in `pcm_free_private` after the
/// last op).
unsafe fn pcm_data<'a>(
    substream: *mut bindings::snd_pcm_substream,
) -> ArcBorrow<'a, SndSocT8140AopData> {
    // SAFETY: by the caller's contract.
    unsafe { Arc::<SndSocT8140AopData>::borrow((*substream).private_data.cast()) }
}

/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn lpai_pcm_open(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the LPAI PCM.
    let data = unsafe { pcm_data(substream) };
    let hw = bindings::snd_pcm_hardware {
        info: bindings::SNDRV_PCM_INFO_MMAP
            | bindings::SNDRV_PCM_INFO_MMAP_VALID
            | bindings::SNDRV_PCM_INFO_INTERLEAVED,
        formats: bindings::BINDINGS_SNDRV_PCM_FMTBIT_S32_LE,
        subformats: 0,
        rates: bindings::SNDRV_PCM_RATE_16000,
        rate_min: LPAI_RATE,
        rate_max: LPAI_RATE,
        channels_min: LPAI_CHANNELS,
        channels_max: LPAI_CHANNELS,
        buffer_bytes_max: LPAI_PERIOD_BYTES * LPAI_PERIODS_MAX as usize,
        period_bytes_min: LPAI_PERIOD_BYTES,
        period_bytes_max: LPAI_PERIOD_BYTES,
        periods_min: 2,
        periods_max: LPAI_PERIODS_MAX,
        fifo_size: 0,
    };
    // SAFETY: ALSA calls this op with a live substream whose runtime exists
    // for the op's duration.
    unsafe {
        (*(*substream).runtime).hw = hw;
    }
    data.running.store(false, Relaxed);
    let mut st = data.stream.lock();
    st.substream = substream;
    st.copied = None;
    st.hw_ptr_bytes = 0;
    st.period_acc = 0;
    data.hw_ptr_frames.store(0, Release);
    0
}

/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn lpai_pcm_close(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the LPAI PCM.
    let data = unsafe { pcm_data(substream) };
    data.running.store(false, Relaxed);
    {
        let mut st = data.stream.lock();
        st.substream = ptr::null_mut();
    }
    if data.powered.xchg(false, Relaxed) {
        let stopped = data.lpai_run_put();
        data.lpai_gate.release(&data.dev, stopped.is_ok());
        if let Err(e) = stopped {
            dev_err!(data.dev, "unable to return lpai to idle\n");
            return e.to_errno();
        }
    }
    0
}

/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn lpai_pcm_prepare(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the LPAI PCM.
    let data = unsafe { pcm_data(substream) };
    {
        let mut st = data.stream.lock();
        // SAFETY: ALSA calls this op with a live substream; its runtime and
        // DMA buffer exist between hw_params and hw_free, which bracket
        // prepare.
        st.buffer_bytes = unsafe { (*(*substream).runtime).dma_bytes };
        st.hw_ptr_bytes = 0;
        st.period_acc = 0;
        st.copied = None;
        data.hw_ptr_frames.store(0, Release);
    }
    if !data.powered.load(Relaxed) {
        // Refused: the stream stays set up and trigger START refuses it.
        if !data.lpai_gate.admit_at_prepare(&data.dev, || data.lpai_idle()) {
            return 0;
        }
        if let Err(e) = data.lpai_run_get() {
            dev_err!(data.dev, "unable to run lpai\n");
            data.lpai_gate.release(&data.dev, true);
            return e.to_errno();
        }
        data.powered.store(true, Relaxed);
    }
    0
}

/// Called with the ALSA stream lock held: only the run flag changes here,
/// the counters were reset by prepare.
///
/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn lpai_pcm_trigger(
    substream: *mut bindings::snd_pcm_substream,
    cmd: i32,
) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the LPAI PCM.
    let data = unsafe { pcm_data(substream) };
    match cmd as u32 {
        bindings::SNDRV_PCM_TRIGGER_START | bindings::SNDRV_PCM_TRIGGER_RESUME => {
            if !data.lpai_gate.admitted() {
                return EPERM.to_errno();
            }
            data.running.store(true, Relaxed);
            0
        }
        bindings::SNDRV_PCM_TRIGGER_STOP | bindings::SNDRV_PCM_TRIGGER_SUSPEND => {
            data.running.store(false, Relaxed);
            0
        }
        _ => EINVAL.to_errno(),
    }
}

/// Called after a stop, without the ALSA stream lock, before the buffer is
/// reallocated or freed (hw_params, hw_free) or the counters are reset
/// (prepare).  The trigger only clears the run flag, so a report that saw
/// the stream running may still be copying into the buffer: it holds the
/// stream lock for the whole copy, so taking that lock waits for it, and
/// every report after it sees the flag clear.
///
/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn lpai_pcm_sync_stop(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the LPAI PCM.
    let data = unsafe { pcm_data(substream) };
    drop(data.stream.lock());
    0
}

/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn lpai_pcm_pointer(
    substream: *mut bindings::snd_pcm_substream,
) -> bindings::snd_pcm_uframes_t {
    // SAFETY: ALSA calls this op with a live substream of the LPAI PCM.
    let data = unsafe { pcm_data(substream) };
    data.hw_ptr_frames.load(Acquire) as bindings::snd_pcm_uframes_t
}

/// The microphone array's capture: the LEAP produces float32 into the ADMAC
/// channel requested here; the channel's SRAM registers only answer while
/// its own LEAP leaf is powered, so the service (and with it the leaves)
/// comes up before the request and goes down after the release.
///
/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn hpai_pcm_open(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the HPAI PCM.
    let data = unsafe { pcm_data(substream) };
    let chan = match data.hpai_open_chan() {
        Ok(chan) => chan,
        Err(e) => return e.to_errno(),
    };
    let mut hw = dmaengine_hw();
    hw.rates = bindings::SNDRV_PCM_RATE_48000;
    hw.rate_min = HPAI_RATE;
    hw.rate_max = HPAI_RATE;
    hw.channels_min = HPAI_CHANNELS;
    hw.channels_max = HPAI_CHANNELS;
    let ret = pcm_open_dmaengine(
        substream,
        chan,
        hw,
        bindings::BINDINGS_SNDRV_PCM_FMTBIT_FLOAT_LE,
    );
    if ret < 0 {
        data.hpai_close(|| {
            // SAFETY: `chan` was requested above and is not attached to the
            // substream when the open failed; release and suspend its ADMAC
            // synchronously before `hpai_close` drops the LEAP leaves, `hpai`,
            // and `cout`.
            unsafe { release_dma_chan_and_suspend(chan) }
        });
    }
    ret
}

/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn hpai_pcm_close(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the HPAI PCM.
    let data = unsafe { pcm_data(substream) };
    data.hpai_close(|| {
        // SAFETY: the substream is live and its dmaengine runtime was set up
        // by `snd_dmaengine_pcm_open` in `hpai_pcm_open`; `hpai_close` stops
        // the firmware stream before releasing and synchronously suspending
        // the ADMAC channel, then drops the LEAP leaves, `hpai`, and `cout`.
        unsafe { close_pcm_chan_and_suspend(substream) }
    })
}

/// The trigger commands that let the stream move samples.
fn starts(cmd: i32) -> bool {
    matches!(
        cmd as u32,
        bindings::SNDRV_PCM_TRIGGER_START
            | bindings::SNDRV_PCM_TRIGGER_RESUME
            | bindings::SNDRV_PCM_TRIGGER_PAUSE_RELEASE
    )
}

/// Admission through the display indicator, which may sleep: the dmaengine
/// runtime was set up at open, and the DMA start followed by the queued
/// firmware run belong to trigger.  (ALSA calls the prepare op
/// unconditionally, so it must exist: without it the first hpai prepare
/// jumped to address 0.)
///
/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn hpai_pcm_prepare(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the HPAI PCM.
    let data = unsafe { pcm_data(substream) };
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `hpai_pcm_open`.
    let chan = unsafe { bindings::snd_dmaengine_pcm_get_chan(substream) };
    if !chan.is_null() {
        // SAFETY: ALSA calls prepare with the stream stopped; mark the channel
        // lost so apple-admac reprograms carveout and config if a system sleep
        // power-gated its ADMAC leaf domain while the stream remained open.
        unsafe { bindings::apple_admac_chan_lost(chan) };
    }
    // The array runs only after its first trigger START: admit it first.  A
    // refusal leaves the stream set up; trigger START refuses it.
    data.hpai_gate.admit_at_prepare(&data.dev, || data.hpai_stop());
    0
}

/// Trigger, with the ALSA stream lock held: the DMA first, then the
/// sleeping firmware start queued behind it.
///
/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn hpai_pcm_trigger(
    substream: *mut bindings::snd_pcm_substream,
    cmd: i32,
) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the HPAI PCM.
    let data = unsafe { pcm_data(substream) };
    if starts(cmd) && !data.hpai_gate.admitted() {
        return EPERM.to_errno();
    }
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `hpai_pcm_open`.
    let ret = unsafe { bindings::snd_dmaengine_pcm_trigger(substream, cmd) };
    if ret < 0 {
        return ret;
    }
    match cmd as u32 {
        bindings::SNDRV_PCM_TRIGGER_START
        | bindings::SNDRV_PCM_TRIGGER_RESUME
        | bindings::SNDRV_PCM_TRIGGER_PAUSE_RELEASE => {
            data.hpai_want_run.store(true, Relaxed);
            // Err = already queued: the pending run will see want_run.
            let _ = workqueue::system_dfl().enqueue::<_, HPAI_START_WORK>(Arc::from(data));
        }
        _ => data.hpai_want_run.store(false, Relaxed),
    }
    0
}

/// The trigger stops the DMA asynchronously: wait for any queued firmware
/// start and for the channel to stop and finish its completion callbacks
/// before ALSA reuses or frees the buffer.
///
/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn hpai_pcm_sync_stop(substream: *mut bindings::snd_pcm_substream) -> i32 {
    // SAFETY: ALSA calls this op with a live substream of the HPAI PCM.
    let data = unsafe { pcm_data(substream) };
    data.flush_hpai_start();
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `hpai_pcm_open`.
    unsafe { bindings::snd_dmaengine_pcm_sync_stop(substream) }
}

/// # Safety
///
/// Called by ALSA with a live substream of this card's PCM, whose private
/// data is the driver's `Arc`.
unsafe extern "C" fn hpai_pcm_hw_params(
    substream: *mut bindings::snd_pcm_substream,
    params: *mut bindings::snd_pcm_hw_params,
) -> i32 {
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `hpai_pcm_open`.
    let chan = unsafe { bindings::snd_dmaengine_pcm_get_chan(substream) };
    let mut cfg = bindings::dma_slave_config::default();
    // SAFETY: the substream and the hardware parameters are live for the op.
    let rc = unsafe { bindings::snd_hwparams_to_dma_slave_config(substream, params, &mut cfg) };
    if rc < 0 {
        return rc;
    }
    // One stereo frame per burst.
    cfg.src_port_window_size = HPAI_CHANNELS;
    // SAFETY: `chan` is the live channel behind this substream's dmaengine runtime.
    unsafe {
        match (*(*chan).device).device_config {
            Some(f) => f(chan, &mut cfg),
            None => ENOSYS.to_errno(),
        }
    }
}

/// # Safety
///
/// Called once by ALSA when the PCM goes away, with the `Arc` leaked into
/// its private data at probe.
pub(super) unsafe extern "C" fn pcm_free_private(pcm: *mut bindings::snd_pcm) {
    // SAFETY: this is the `Arc` leaked into the PCM's private data at probe;
    // ALSA calls this once, when the PCM goes away.
    unsafe {
        Arc::<SndSocT8140AopData>::from_foreign((*pcm).private_data.cast());
    }
}

/// Set up a dmaengine-backed substream on `chan`: a managed buffer on the
/// DMA device (once per substream), `hw` refined by the channel's
/// capabilities and its formats narrowed to `formats`, then the dmaengine
/// runtime.  On failure the channel is left with the caller.
pub(super) fn pcm_open_dmaengine(
    substream: *mut bindings::snd_pcm_substream,
    chan: *mut bindings::dma_chan,
    mut hw: bindings::snd_pcm_hardware,
    formats: u64,
) -> i32 {
    // SAFETY: the callers hand over a live substream and a channel they
    // requested.
    let unallocated =
        unsafe { (*substream).dma_buffer.dev.type_ == bindings::SNDRV_DMA_TYPE_UNKNOWN as i32 };
    if unallocated {
        // SAFETY: as above; the channel's device is the DMA controller and
        // outlives the buffer, which ALSA frees with the PCM.
        let ret = unsafe {
            bindings::snd_pcm_set_managed_buffer(
                substream,
                bindings::SNDRV_DMA_TYPE_DEV as i32,
                (*(*chan).device).dev,
                0,
                0,
            )
        };
        if ret < 0 {
            return ret;
        }
    }
    let mut dma_data = bindings::snd_dmaengine_dai_dma_data::default();
    // SAFETY: the substream and the channel are live for the call.
    let ret = unsafe {
        bindings::snd_dmaengine_pcm_refine_runtime_hwparams(substream, &mut dma_data, &mut hw, chan)
    };
    if ret < 0 {
        return ret;
    }
    // The refinement describes the bus widths the channel can move, not the
    // sample representation; the LEAP produces and consumes one encoding.
    hw.formats &= formats;
    if hw.formats == 0 {
        return EINVAL.to_errno();
    }
    // A system sleep stops the services, and only a prepare starts them all again. Offer
    // neither resume nor pause: a transfer paused by the suspend would block the next start.
    hw.info &= !(bindings::SNDRV_PCM_INFO_PAUSE | bindings::SNDRV_PCM_INFO_RESUME);
    // SAFETY: the substream's runtime exists for the op's duration; the
    // dmaengine open attaches `chan` to it on success.
    unsafe {
        (*(*substream).runtime).hw = hw;
        bindings::snd_dmaengine_pcm_open(substream, chan)
    }
}

pub(super) const LPAI_OPS: bindings::snd_pcm_ops = bindings::snd_pcm_ops {
    open: Some(lpai_pcm_open),
    close: Some(lpai_pcm_close),
    prepare: Some(lpai_pcm_prepare),
    trigger: Some(lpai_pcm_trigger),
    pointer: Some(lpai_pcm_pointer),
    ioctl: None,
    hw_params: None,
    hw_free: None,
    sync_stop: Some(lpai_pcm_sync_stop),
    get_time_info: None,
    fill_silence: None,
    copy: None,
    page: None,
    mmap: None,
    ack: None,
};

pub(super) const HPAI_OPS: bindings::snd_pcm_ops = bindings::snd_pcm_ops {
    open: Some(hpai_pcm_open),
    close: Some(hpai_pcm_close),
    prepare: Some(hpai_pcm_prepare),
    trigger: Some(hpai_pcm_trigger),
    pointer: Some(bindings::snd_dmaengine_pcm_pointer),
    ioctl: None,
    hw_params: Some(hpai_pcm_hw_params),
    hw_free: None,
    sync_stop: Some(hpai_pcm_sync_stop),
    get_time_info: None,
    fill_silence: None,
    copy: None,
    page: None,
    mmap: None,
    ack: None,
};
