// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple T8140 ASoC component, DPCM front-end PCMs, and back-end DAIs.
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

use core::{
    mem,
    ptr,
    slice, //
};

use crate::aop_spkr::{dmaengine_hw, PCM_PERIOD_BYTES_MIN};
use kernel::{
    bindings,
    error::from_err_ptr,
    prelude::*,
    sync::{
        atomic::Relaxed,
        Arc, //
    },
    types::Opaque,
    workqueue, //
};

use super::{
    mic_pcm::pcm_open_dmaengine,
    speaker::{
        spkr_f32_bits, spkr_gain_q31, REG_SPKR_FULL_SCALE, REG_SPKR_VOLUME, SPKR_BUFFER_MAX,
        SPKR_VOLUME_MAX, SPKR_VOLUME_TLV,
    },
    SndSocT8140AopData, SPKR_START_WORK,
};

// ---- ASoC component: DPCM front-end PCMs on the ADMAC channels, back-end
// DAIs on the AOP output services (macaudio's J700 variant links them) ----

/// Front-end PCM DAIs ("j700-pcm-N"): 0 the jack (playback and the headset
/// microphone), 1 the speaker (playback only), 2 the speaker tap (capture).
const FE_COUNT: usize = 3;
/// DMA channel names per front-end and stream (dma-names on the audio
/// child): [playback, capture].  The primary front-end is the jack: cout on
/// base-ns TX2, cin (the headset microphone) on base-ns RX2.  The speaker
/// front-end's "spkr" channel is on the LEAP ADMAC: requesting it touches
/// the channel's SRAM registers, which only answer with its leaf powered.
const FE_DMA_NAMES: [[Option<&core::ffi::CStr>; 2]; FE_COUNT] = [
    [Some(c"cout"), Some(c"cin")],
    [Some(c"spkr"), None],
    [None, Some(c"spkr-tap")],
];
/// The front-end that plays the internal speaker (j700-pcm-1, the card's
/// "Secondary" PCM): its data goes through `spkr_copy` below.
const FE_SPKR: usize = 1;

/// Audio data from a live ASoC component's separately owned context.
///
/// # Safety
///
/// `component` must belong to this driver's live per-instance descriptor.
/// The descriptor/context outlives synchronous registration and unregister.
unsafe fn component_data<'a>(
    component: *mut bindings::snd_soc_component,
) -> &'a SndSocT8140AopData {
    // SAFETY: by the caller's contract.
    unsafe { &component_context(component).data }
}

/// The stable context behind this component's descriptor.
///
/// # Safety
///
/// As for [`component_data`].
unsafe fn component_context<'a>(component: *mut bindings::snd_soc_component) -> &'a AsocContext {
    // SAFETY: by the caller's contract.
    let descriptor = unsafe { (*component).driver };
    // SAFETY: AsocContext is repr(C), with the descriptor as its first field.
    // C keeps the exact descriptor pointer passed to registration.
    unsafe { &*descriptor.cast::<AsocContext>() }
}

/// The ASoC runtime of a substream.
///
/// # Safety
///
/// `substream` must be live and belong to one of this component's links.
unsafe fn substream_rtd(
    substream: *mut bindings::snd_pcm_substream,
) -> *mut bindings::snd_soc_pcm_runtime {
    // SAFETY: by the caller's contract.
    unsafe {
        (*substream)
            .private_data
            .cast::<bindings::snd_soc_pcm_runtime>()
    }
}

/// Whether a runtime is a DPCM back-end (no PCM of its own).
///
/// # Safety
///
/// `rtd` must be a live ASoC runtime.
unsafe fn rtd_is_be(rtd: *mut bindings::snd_soc_pcm_runtime) -> bool {
    // SAFETY: by the caller's contract.
    unsafe { (*(*rtd).dai_link).no_pcm() != 0 }
}

/// The first CPU DAI of a runtime.
///
/// # Safety
///
/// `rtd` must be a live ASoC runtime.
unsafe fn rtd_cpu_dai(rtd: *mut bindings::snd_soc_pcm_runtime) -> *mut bindings::snd_soc_dai {
    // SAFETY: by the caller's contract.
    unsafe { *(*rtd).dais }
}

/// DAI ids: 0 means "assign one" to ASoC, so the front-ends carry 1..=3
/// (index + 1) and the back-ends start at 10.
const FE_DAI_ID_BASE: u32 = 1;
const BE_DAI_ID_COUT: u32 = 10;
const BE_DAI_ID_SPKR: u32 = 11;

/// The front-end index of a runtime, `None` for a back-end.
///
/// # Safety
///
/// `rtd` must be a live ASoC runtime of one of this component's links.
unsafe fn fe_index(rtd: *mut bindings::snd_soc_pcm_runtime) -> Option<usize> {
    // SAFETY: by the caller's contract.
    let id = unsafe { (*rtd_cpu_dai(rtd)).id } as u32;
    if id >= FE_DAI_ID_BASE && id < FE_DAI_ID_BASE + FE_COUNT as u32 {
        Some((id - FE_DAI_ID_BASE) as usize)
    } else {
        None
    }
}

/// # Safety
///
/// `substream` must be live.
unsafe fn substream_is_playback(substream: *mut bindings::snd_pcm_substream) -> bool {
    // SAFETY: by the caller's contract.
    let stream = unsafe { (*substream).stream };
    stream == bindings::SNDRV_PCM_STREAM_PLAYBACK as i32
}

/// Front-end open: hold the AOP service and its ADMAC (and LEAP serializer)
/// leaves powered, then request the stream's ADMAC channel and set the
/// substream up on it.  The AOP fabric and ADMAC/LEAP leaves stay gated while
/// idle, so every front-end holds a service reference from open to close (the
/// back-end holds its own reference while the service runs).
///
/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_open(
    component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
) -> i32 {
    // SAFETY: ASoC calls this op on a component whose descriptor/context stays live
    // throughout registration, use and unregister.
    let data = unsafe { component_data(component) };
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    let rtd = unsafe { substream_rtd(substream) };
    // SAFETY: as above.
    if unsafe { rtd_is_be(rtd) } {
        return 0;
    }
    // SAFETY: as above.
    let Some(fe) = (unsafe { fe_index(rtd) }) else {
        return EINVAL.to_errno();
    };
    // SAFETY: the substream is live for the duration of the op.
    let playback = unsafe { substream_is_playback(substream) };
    let Some(name) = FE_DMA_NAMES[fe][usize::from(!playback)] else {
        return ENODEV.to_errno();
    };
    if let Err(e) = data.fe_open_power(fe, playback) {
        return e.to_errno();
    }
    // SAFETY: the platform device is live and the channel name is
    // NUL-terminated.
    let chan = match from_err_ptr(unsafe {
        bindings::dma_request_chan(data.dev.as_raw(), name.as_char_ptr())
    }) {
        Ok(chan) => chan,
        Err(e) => {
            dev_err!(
                data.dev,
                "front-end {}: DMA channel {:?} unavailable: {:?}\n",
                fe,
                name,
                e
            );
            data.fe_close_power(fe, playback);
            return e.to_errno();
        }
    };
    let mut hw = dmaengine_hw();
    let mut formats = u64::MAX;
    if fe == FE_SPKR {
        // S32 in, converted by `asoc_pcm_copy` through the ceiling into the
        // float32 the LEAP consumes: no mmap, and a bounded queue.
        hw.info = bindings::SNDRV_PCM_INFO_INTERLEAVED;
        hw.buffer_bytes_max = SPKR_BUFFER_MAX;
        hw.periods_max = (SPKR_BUFFER_MAX / PCM_PERIOD_BYTES_MIN) as u32;
        formats = bindings::BINDINGS_SNDRV_PCM_FMTBIT_S32_LE;
    }
    let ret = pcm_open_dmaengine(substream, chan, hw, formats);
    if ret < 0 {
        // SAFETY: `chan` was requested above and is not attached to the
        // substream when the open failed; mark it lost in case
        // `fe_close_power` idles the service and AOP gates the fabric.
        unsafe {
            bindings::apple_admac_chan_lost(chan);
            bindings::dma_release_channel(chan);
        }
        data.fe_close_power(fe, playback);
    }
    ret
}

/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_close(
    component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
) -> i32 {
    // SAFETY: ASoC calls this op on a component whose descriptor/context stays live
    // throughout registration, use and unregister.
    let data = unsafe { component_data(component) };
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    let rtd = unsafe { substream_rtd(substream) };
    // SAFETY: as above.
    if unsafe { rtd_is_be(rtd) } {
        return 0;
    }
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `asoc_pcm_open`.
    let chan = unsafe { bindings::snd_dmaengine_pcm_get_chan(substream) };
    if !chan.is_null() {
        // SAFETY: the channel is stopped in close and may lose state when AOP
        // powers down the audio fabric on `idle`.
        unsafe { bindings::apple_admac_chan_lost(chan) };
    }
    // SAFETY: as above.
    let ret = unsafe { bindings::snd_dmaengine_pcm_close_release_chan(substream) };
    // SAFETY: as for `rtd_is_be`.
    if let Some(fe) = unsafe { fe_index(rtd) } {
        // SAFETY: the substream is live for the duration of the op.
        data.fe_close_power(fe, unsafe { substream_is_playback(substream) });
    }
    ret
}

/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_hw_params(
    _component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
    params: *mut bindings::snd_pcm_hw_params,
) -> i32 {
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    if unsafe { rtd_is_be(substream_rtd(substream)) } {
        return 0;
    }
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `asoc_pcm_open`.
    let chan = unsafe { bindings::snd_dmaengine_pcm_get_chan(substream) };
    let mut cfg = bindings::dma_slave_config::default();
    // SAFETY: the substream and the hardware parameters are live for the op.
    let rc = unsafe { bindings::snd_hwparams_to_dma_slave_config(substream, params, &mut cfg) };
    if rc < 0 {
        return rc;
    }
    // Interval query for the channel count: bindgen has no inline helper.
    // SAFETY: ASoC calls hw_params with a live `snd_pcm_hw_params`.
    let channels = unsafe {
        let iv = &(*params).intervals[(bindings::SNDRV_PCM_HW_PARAM_CHANNELS
            - bindings::SNDRV_PCM_HW_PARAM_FIRST_INTERVAL)
            as usize];
        iv.min
    };
    // The ADMAC moves one frame per burst, up to four words wide.
    let window = core::cmp::min(channels, 4);
    // SAFETY: the substream is live for the duration of the op.
    if unsafe { substream_is_playback(substream) } {
        cfg.dst_port_window_size = window;
    } else {
        cfg.src_port_window_size = window;
    }
    // SAFETY: `chan` is the live channel behind this substream's dmaengine runtime.
    unsafe {
        match (*(*chan).device).device_config {
            Some(f) => f(chan, &mut cfg),
            None => ENOSYS.to_errno(),
        }
    }
}

/// Clear old words before a new speaker stream or recovery from a revoked
/// protection lease; the queued firmware start follows the DMA trigger.
///
/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_prepare(
    _component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
) -> i32 {
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    let rtd = unsafe { substream_rtd(substream) };
    // SAFETY: as above.
    if unsafe { rtd_is_be(rtd) } || unsafe { fe_index(rtd) } != Some(FE_SPKR) {
        return 0;
    }
    // SAFETY: ALSA calls this op with a live substream; its runtime and DMA
    // buffer exist between hw_params and hw_free, which bracket prepare.
    let (area, bytes) = unsafe {
        let runtime = (*substream).runtime;
        ((*runtime).dma_area, (*runtime).dma_bytes)
    };
    if !area.is_null() && bytes != 0 {
        // SAFETY: the managed buffer is dma_bytes long and no DMA runs before
        // trigger START.
        unsafe { ptr::write_bytes(area, 0, bytes) };
    }
    0
}

/// Copy between userspace and the front-end buffers.  The speaker front-end
/// converts and limits; the jack front-ends copy verbatim (their buffers are
/// also mmap-able, this path serves read()/write()).
///
/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_copy(
    component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
    _channel: i32,
    pos: usize,
    iter: *mut bindings::iov_iter,
    bytes: usize,
) -> i32 {
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    let rtd = unsafe { substream_rtd(substream) };
    // SAFETY: as above.
    if unsafe { rtd_is_be(rtd) } {
        return EINVAL.to_errno();
    }
    // SAFETY: ALSA calls this op with a live substream; its runtime and DMA
    // buffer exist between hw_params and hw_free, which bracket every copy.
    let (area, dma_bytes) = unsafe {
        let runtime = (*substream).runtime;
        ((*runtime).dma_area, (*runtime).dma_bytes)
    };
    if area.is_null() || pos.checked_add(bytes).is_none_or(|end| end > dma_bytes) {
        return EINVAL.to_errno();
    }
    // SAFETY: bounds checked against the managed buffer above; ALSA
    // serializes the copies of a substream.
    let dst = unsafe { slice::from_raw_parts_mut(area.add(pos), bytes) };
    // SAFETY: the substream is live for the duration of the op.
    let playback = unsafe { substream_is_playback(substream) };
    if !playback {
        // SAFETY: ALSA hands us a live iov_iter for the whole call.
        let iov = unsafe { kernel::iov::IovIterDest::from_raw(iter) };
        return if iov.copy_to_iter(dst) == bytes {
            0
        } else {
            EFAULT.to_errno()
        };
    }
    // SAFETY: as above.
    let iov = unsafe { kernel::iov::IovIterSource::from_raw(iter) };
    // SAFETY: as for `rtd_is_be`.
    if unsafe { fe_index(rtd) } != Some(FE_SPKR) {
        return if iov.copy_from_iter(dst) == bytes {
            0
        } else {
            EFAULT.to_errno()
        };
    }
    // S32_LE interleaved stereo in, float32 LE out, same byte count.
    // SAFETY: ASoC calls this op on a component whose descriptor/context stays live
    // throughout registration, use and unregister.
    let data = unsafe { component_data(component) };
    let volume = core::cmp::min(data.spkr_volume.load(Relaxed), SPKR_VOLUME_MAX) as usize;
    let gain = spkr_gain_q31(data.spkr_full_scale.load(Relaxed), volume);
    let mut chunk = [0u8; 512];
    let mut off = 0;
    while off < bytes {
        let n = core::cmp::min(chunk.len(), bytes - off) & !3;
        if n == 0 {
            return EINVAL.to_errno();
        }
        if iov.copy_from_iter(&mut chunk[..n]) != n {
            return EFAULT.to_errno();
        }
        for (i, word) in chunk[..n].chunks_exact(4).enumerate() {
            let sample = i32::from_le_bytes([word[0], word[1], word[2], word[3]]);
            let bits = spkr_f32_bits(sample, gain);
            dst[off + i * 4..off + i * 4 + 4].copy_from_slice(&bits.to_le_bytes());
        }
        off += n;
    }
    0
}

/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_trigger(
    _component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
    cmd: i32,
) -> i32 {
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    if unsafe { rtd_is_be(substream_rtd(substream)) } {
        return 0;
    }
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `asoc_pcm_open`.
    unsafe { bindings::snd_dmaengine_pcm_trigger(substream, cmd) }
}

/// Front-end stop synchronization, as for the microphone array: the trigger
/// stops the DMA asynchronously, so wait for the channel to stop and for its
/// completion callbacks to finish before ALSA reuses or frees the buffer.
///
/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_sync_stop(
    _component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
) -> i32 {
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    if unsafe { rtd_is_be(substream_rtd(substream)) } {
        return 0;
    }
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `asoc_pcm_open`.
    unsafe { bindings::snd_dmaengine_pcm_sync_stop(substream) }
}

/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_pcm_pointer(
    _component: *mut bindings::snd_soc_component,
    substream: *mut bindings::snd_pcm_substream,
) -> bindings::snd_pcm_uframes_t {
    // SAFETY: ASoC hands its ops a live substream whose private data is the
    // `snd_soc_pcm_runtime` of one of this component's links.
    if unsafe { rtd_is_be(substream_rtd(substream)) } {
        // -ENOTSUPP as the pointer callback returns it (mca does the same).
        return (-i64::from(bindings::ENOTSUPP)) as bindings::snd_pcm_uframes_t;
    }
    // SAFETY: the substream is live and its dmaengine runtime was set up by
    // `snd_dmaengine_pcm_open` in `asoc_pcm_open`.
    unsafe { bindings::snd_dmaengine_pcm_pointer(substream) }
}

/// The component's register file: the speaker volume, read and written by
/// the standard volsw control helpers.
///
/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_component_read(
    component: *mut bindings::snd_soc_component,
    reg: u32,
) -> u32 {
    // SAFETY: ASoC calls this op on a component whose descriptor/context stays live
    // throughout registration, use and unregister.
    let data = unsafe { component_data(component) };
    match reg {
        REG_SPKR_VOLUME => data.spkr_volume.load(Relaxed),
        REG_SPKR_FULL_SCALE => u32::from(data.spkr_full_scale.load(Relaxed)),
        _ => 0,
    }
}

/// # Safety
///
/// Called by ASoC on this driver's registered component, with live
/// arguments belonging to one of its links.
unsafe extern "C" fn asoc_component_write(
    component: *mut bindings::snd_soc_component,
    reg: u32,
    val: u32,
) -> i32 {
    // SAFETY: ASoC calls this op on a component whose descriptor/context stays live
    // throughout registration, use and unregister.
    let data = unsafe { component_data(component) };
    match reg {
        REG_SPKR_VOLUME => {
            data.spkr_volume
                .store(core::cmp::min(val, SPKR_VOLUME_MAX), Relaxed);
            0
        }
        REG_SPKR_FULL_SCALE => {
            data.spkr_full_scale.store(val != 0, Relaxed);
            0
        }
        _ => EINVAL.to_errno(),
    }
}

/// Driver data from one of this component's DAIs.
///
/// # Safety
///
/// `dai` must be a live DAI of this driver's registered component.
unsafe fn dai_data<'a>(dai: *mut bindings::snd_soc_dai) -> &'a SndSocT8140AopData {
    // SAFETY: by the caller's contract.
    unsafe { component_data((*dai).component) }
}

/// The ASoC context of one of this component's DAIs.
///
/// # Safety
///
/// As for [`dai_data`].
unsafe fn dai_context<'a>(dai: *mut bindings::snd_soc_dai) -> &'a AsocContext {
    // SAFETY: by the caller's contract.
    unsafe { component_context((*dai).component) }
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn dai_accept_fmt(_dai: *mut bindings::snd_soc_dai, _fmt: u32) -> i32 {
    // The AOP runs the serializers: the format, slots and clocks are the
    // firmware's, whatever the machine driver asks for.
    0
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn dai_accept_sysclk(
    _dai: *mut bindings::snd_soc_dai,
    _id: i32,
    _freq: u32,
    _dir: i32,
) -> i32 {
    0
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn dai_accept_bclk_ratio(_dai: *mut bindings::snd_soc_dai, _ratio: u32) -> i32 {
    0
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn cout_dai_startup(
    substream: *mut bindings::snd_pcm_substream,
    dai: *mut bindings::snd_soc_dai,
) -> i32 {
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let data = unsafe { dai_data(dai) };
    // SAFETY: the substream is live for the duration of the op.
    match data.jack_startup(unsafe { substream_is_playback(substream) }) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn cout_dai_prepare(
    substream: *mut bindings::snd_pcm_substream,
    dai: *mut bindings::snd_soc_dai,
) -> i32 {
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let data = unsafe { dai_data(dai) };
    // SAFETY: the substream is live for the duration of the op.
    match data.jack_prepare(unsafe { substream_is_playback(substream) }) {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn cout_dai_shutdown(
    substream: *mut bindings::snd_pcm_substream,
    dai: *mut bindings::snd_soc_dai,
) {
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let data = unsafe { dai_data(dai) };
    // SAFETY: the substream is live for the duration of the op.
    data.jack_shutdown(unsafe { substream_is_playback(substream) });
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn spkr_dai_startup(
    substream: *mut bindings::snd_pcm_substream,
    dai: *mut bindings::snd_soc_dai,
) -> i32 {
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let data = unsafe { dai_data(dai) };
    // SAFETY: the substream is live for the duration of the op.
    let ret = if unsafe { substream_is_playback(substream) } {
        data.spkr_startup()
    } else {
        data.sense_startup()
    };
    match ret {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// The tap (capture) side runs from prepare: the RX DMA is armed by then
/// and a capture may start before or after the speaker plays.
///
/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn spkr_dai_prepare(
    substream: *mut bindings::snd_pcm_substream,
    dai: *mut bindings::snd_soc_dai,
) -> i32 {
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let data = unsafe { dai_data(dai) };
    // SAFETY: the substream is live for the duration of the op.
    let ret = if unsafe { substream_is_playback(substream) } {
        data.spkr_prepare()
    } else {
        data.sense_prepare()
    };
    match ret {
        Ok(()) => 0,
        Err(e) => e.to_errno(),
    }
}

/// Atomic context: queue the sleeping start, or note the stop (playback
/// only; the tap side needs nothing here).
///
/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn spkr_dai_trigger(
    substream: *mut bindings::snd_pcm_substream,
    cmd: i32,
    dai: *mut bindings::snd_soc_dai,
) -> i32 {
    // SAFETY: the substream is live for the duration of the op.
    if !unsafe { substream_is_playback(substream) } {
        return 0;
    }
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let context = unsafe { dai_context(dai) };
    match cmd as u32 {
        bindings::SNDRV_PCM_TRIGGER_START
        | bindings::SNDRV_PCM_TRIGGER_RESUME
        | bindings::SNDRV_PCM_TRIGGER_PAUSE_RELEASE => {
            context.data.spkr_want_run.store(true, Relaxed);
            // Err = already queued: the pending run will see want_run.
            let _ = workqueue::system_dfl().enqueue::<_, SPKR_START_WORK>(context.data.clone());
            0
        }
        bindings::SNDRV_PCM_TRIGGER_STOP
        | bindings::SNDRV_PCM_TRIGGER_SUSPEND
        | bindings::SNDRV_PCM_TRIGGER_PAUSE_PUSH => {
            context.data.spkr_want_run.store(false, Relaxed);
            0
        }
        _ => EINVAL.to_errno(),
    }
}

/// # Safety
///
/// Called by ASoC with a live DAI of this driver's registered component
/// (and a live substream where one is passed).
unsafe extern "C" fn spkr_dai_shutdown(
    substream: *mut bindings::snd_pcm_substream,
    dai: *mut bindings::snd_soc_dai,
) {
    // SAFETY: ASoC calls DAI ops with a DAI of our registered component.
    let data = unsafe { dai_data(dai) };
    // SAFETY: the substream is live for the duration of the op.
    if unsafe { substream_is_playback(substream) } {
        data.spkr_shutdown();
    } else {
        data.sense_shutdown();
    }
}

/// The DAI operation tables, built once per instance (the C descriptors
/// hold function pointers, which have no constant zero form in Rust).
struct DaiOps {
    cout: bindings::snd_soc_dai_ops,
    spkr: bindings::snd_soc_dai_ops,
    fe: bindings::snd_soc_dai_ops,
}

impl DaiOps {
    fn new() -> Self {
        let fe = bindings::snd_soc_dai_ops {
            set_fmt: Some(dai_accept_fmt),
            set_sysclk: Some(dai_accept_sysclk),
            set_bclk_ratio: Some(dai_accept_bclk_ratio),
            ..Default::default()
        };
        DaiOps {
            cout: bindings::snd_soc_dai_ops {
                startup: Some(cout_dai_startup),
                prepare: Some(cout_dai_prepare),
                shutdown: Some(cout_dai_shutdown),
                ..fe
            },
            spkr: bindings::snd_soc_dai_ops {
                startup: Some(spkr_dai_startup),
                prepare: Some(spkr_dai_prepare),
                trigger: Some(spkr_dai_trigger),
                shutdown: Some(spkr_dai_shutdown),
                ..fe
            },
            fe,
        }
    }
}

fn pcm_stream(
    name: &'static core::ffi::CStr,
    formats: u64,
    channels: u32,
) -> bindings::snd_soc_pcm_stream {
    bindings::snd_soc_pcm_stream {
        stream_name: name.as_char_ptr(),
        formats,
        rates: bindings::SNDRV_PCM_RATE_48000,
        rate_min: 48000,
        rate_max: 48000,
        channels_min: channels,
        channels_max: channels,
        ..Default::default()
    }
}

/// The AOP-configured serializers take 24-bit samples from the low bits
/// of each 32-bit DMA word: S24_LE.
const OUT_FORMATS: u64 = bindings::BINDINGS_SNDRV_PCM_FMTBIT_S24_LE;
const S32_FORMATS: u64 = bindings::BINDINGS_SNDRV_PCM_FMTBIT_S32_LE;

/// The DAI table: [0] the cout back-end, [1..=3] the front-end PCMs, [4] the
/// speaker back-end.  The order is ABI: `sound-dai = <&aop_audio N>` in the
/// machine DTS indexes this array, so `<&aop_audio 0>` is cout and
/// `<&aop_audio 4>` is spkr.  New DAIs go at the end; inserting one
/// renumbers every DAI after it and silently repoints the existing links.
pub(super) const DAI_COUNT: usize = 2 + FE_COUNT;

fn dai_drivers(ops: &DaiOps) -> [bindings::snd_soc_dai_driver; DAI_COUNT] {
    [
        bindings::snd_soc_dai_driver {
            name: c"cout".as_char_ptr(),
            id: BE_DAI_ID_COUT,
            ops: &ops.cout,
            playback: pcm_stream(c"COUT TX", OUT_FORMATS, 2),
            // cin: the headset microphone, one 32-bit slot per frame
            capture: pcm_stream(c"CIN RX", OUT_FORMATS, 1),
            ..Default::default()
        },
        bindings::snd_soc_dai_driver {
            name: c"j700-pcm-0".as_char_ptr(),
            id: FE_DAI_ID_BASE,
            ops: &ops.fe,
            playback: pcm_stream(c"PCM0 TX", OUT_FORMATS, 2),
            // macaudio routes "Headset Capture" into PCM0 RX (mono cin)
            capture: pcm_stream(c"PCM0 RX", OUT_FORMATS, 1),
            ..Default::default()
        },
        bindings::snd_soc_dai_driver {
            name: c"j700-pcm-1".as_char_ptr(),
            id: FE_DAI_ID_BASE + 1,
            ops: &ops.fe,
            // the speaker front-end: S32 in, converted through the ceiling
            playback: pcm_stream(c"PCM1 TX", S32_FORMATS, 2),
            ..Default::default()
        },
        bindings::snd_soc_dai_driver {
            name: c"j700-pcm-2".as_char_ptr(),
            id: FE_DAI_ID_BASE + 2,
            ops: &ops.fe,
            // the speaker tap front-end: the words on the speaker wire
            capture: pcm_stream(c"PCM2 RX", S32_FORMATS, 2),
            ..Default::default()
        },
        // The internal speaker back-end: LEAP TX0 under the AOP spkr service,
        // the MAX98360A's SD_MODE driven by its own codec driver; its capture
        // side is the SpeakerTap (base-ns RX1, the tap service).
        bindings::snd_soc_dai_driver {
            name: c"spkr".as_char_ptr(),
            id: BE_DAI_ID_SPKR,
            ops: &ops.spkr,
            playback: pcm_stream(c"SPKR TX", S32_FORMATS, 2),
            capture: pcm_stream(c"SPKR RX", S32_FORMATS, 2),
            ..Default::default()
        },
    ]
}

/// The ASoC component and everything the core keeps pointers into.  C
/// retains the address of `component`, so this is allocated before
/// registration and kept until unregistration has finished all callbacks.
#[repr(C)]
pub(super) struct AsocContext {
    pub(super) component: bindings::snd_soc_component_driver,
    data: Arc<SndSocT8140AopData>,
    pub(super) dais: KBox<Opaque<[bindings::snd_soc_dai_driver; DAI_COUNT]>>,
    _ops: KBox<DaiOps>,
    _controls: KBox<[bindings::snd_kcontrol_new; 1]>,
    // The C mixer helpers modify platform_max under their control locks.
    _volume: KBox<Opaque<bindings::soc_mixer_control>>,
}

const _: () = assert!(mem::offset_of!(AsocContext, component) == 0);

impl AsocContext {
    pub(super) fn new(data: Arc<SndSocT8140AopData>) -> Result<KBox<Self>> {
        let ops = KBox::new(DaiOps::new(), GFP_KERNEL)?;
        let dais = KBox::new(Opaque::new(dai_drivers(&ops)), GFP_KERNEL)?;
        let volume = KBox::new(
            Opaque::new(bindings::soc_mixer_control {
                min: 0,
                max: SPKR_VOLUME_MAX as i32,
                platform_max: SPKR_VOLUME_MAX as i32,
                reg: REG_SPKR_VOLUME as i32,
                rreg: REG_SPKR_VOLUME as i32,
                ..Default::default()
            }),
            GFP_KERNEL,
        )?;
        // SOC_SINGLE_TLV("Speaker Playback Volume", REG_SPKR_VOLUME, 0, 127, 0, tlv)
        let controls = KBox::new(
            [bindings::snd_kcontrol_new {
                iface: bindings::BINDINGS_SNDRV_CTL_ELEM_IFACE_MIXER,
                name: c"Speaker Playback Volume".as_char_ptr(),
                access: bindings::SNDRV_CTL_ELEM_ACCESS_TLV_READ
                    | bindings::SNDRV_CTL_ELEM_ACCESS_READWRITE,
                info: Some(bindings::snd_soc_info_volsw),
                get: Some(bindings::snd_soc_get_volsw),
                put: Some(bindings::snd_soc_put_volsw),
                tlv: bindings::snd_kcontrol_new__bindgen_ty_1 {
                    p: SPKR_VOLUME_TLV.as_ptr(),
                },
                private_value: volume.get() as usize,
                ..Default::default()
            }],
            GFP_KERNEL,
        )?;
        let component = bindings::snd_soc_component_driver {
            name: c"t8140-aop-audio".as_char_ptr(),
            read: Some(asoc_component_read),
            write: Some(asoc_component_write),
            controls: controls.as_ptr(),
            num_controls: 1,
            open: Some(asoc_pcm_open),
            close: Some(asoc_pcm_close),
            hw_params: Some(asoc_pcm_hw_params),
            prepare: Some(asoc_pcm_prepare),
            trigger: Some(asoc_pcm_trigger),
            sync_stop: Some(asoc_pcm_sync_stop),
            pointer: Some(asoc_pcm_pointer),
            copy: Some(asoc_pcm_copy),
            ..Default::default()
        };
        Ok(KBox::new(
            Self {
                component,
                data,
                dais,
                _ops: ops,
                _controls: controls,
                _volume: volume,
            },
            GFP_KERNEL,
        )?)
    }
}
