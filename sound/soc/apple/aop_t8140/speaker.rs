// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Apple T8140 speaker volume tables, ceilings, and S32-to-float32 conversion.
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

use core::mem;

use kernel::bindings;

/// A copy-time gain change must not sit behind a long queue of converted
/// speaker samples: at 48 kHz stereo S32 this bounds the queued audio to
/// 16384 frames (341 ms), while still allowing the largest PipeWire quantum.
pub(super) const SPKR_BUFFER_MAX: usize = 128 * 1024;

/// Digital ceiling of the speaker path under the lease of a protection engine
/// ("Speaker Protection"), as a Q31 gain applied to every sample userspace
/// writes: unity, so a full-scale S32 sample is a float of 1.0, the
/// amplifier's full scale.
///
/// The LEAP consumes float32 with 1.0 as the I2S full scale.  Measured
/// from outside the machine, the same program through the same speaker
/// chain played 5.7-6.0 dB louder on macOS than through a ceiling of 0.5
/// here, flat across the band and the same on four external microphones
/// (2026-11-08), a factor of two.  macOS keeps its speaker output within
/// digital full scale and does not wrap, so a float of 1.0 is the wire's
/// full scale and a ceiling of 0.5 left the amplifiers 6 dB short of it.
///
/// The factor of two that once set the ceiling to 0.5 was read back on the
/// SpeakerTap, which is not the transmitter's format: the ADT describes
/// the speaker stream as 32-bit words and the tap as 24-bit samples in
/// 32-bit slots with its own framing, so the tap's words are not the wire's
/// scale and are not used to set it.  Protection is the job of the engine
/// in the speaker signal path: while it owns the speakers macaudio holds
/// "Speaker Playback Volume" at this full scale, and without an owner 20 dB
/// down with speaker playback refused.
pub(super) const SPKR_CEILING_Q31: i64 = 1 << 31;

/// Digital ceiling under the volume lock of a protection daemon ("Speaker
/// Volume Unlock", speakerguardd 0.1): 0.5, the scale that daemon was
/// calibrated against, unchanged from the kernels that had only that
/// interface.  It is the default: macaudio selects the full scale only
/// while the lease is the interface (REG_SPKR_FULL_SCALE).
pub(super) const SPKR_LEGACY_CEILING_Q31: i64 = 1 << 30;

/// "Speaker Playback Volume": the software gain below the ceiling that
/// macaudio sets (full scale or its safe level), 0.5 dB per
/// step from -63.0 dB (1) to 0 dB (127) relative to SPKR_CEILING_Q31, 0 =
/// mute; entry i = round(SPKR_CEILING_Q31 * 10^(-(127 - i) / 40)).
pub(super) const SPKR_VOLUME_MAX: u32 = 127;
const _: () = assert!(SPKR_VOLUME_Q31[SPKR_VOLUME_MAX as usize] as i64 == SPKR_CEILING_Q31);
pub(super) const SPKR_VOLUME_Q31: [u32; 128] = [
    0, 1520302, 1610386, 1705807, 1806882, 1913947, 2027355, 2147484, 2274730, 2409516, 2552289,
    2703522, 2863715, 3033401, 3213142, 3403532, 3605204, 3818826, 4045106, 4284793, 4538683,
    4807617, 5092486, 5394235, 5713864, 6052431, 6411060, 6790940, 7193328, 7619560, 8071047,
    8549286, 9055863, 9592457, 10160846, 10762914, 11400657, 12076188, 12791747, 13549706,
    14352576, 15203020, 16103856, 17058069, 18068823, 19139468, 20273553, 21474836, 22747301,
    24095163, 25522891, 27035217, 28637155, 30334013, 32131416, 34035322, 36052042, 38188260,
    40451056, 42847932, 45386832, 48076170, 50924863, 53942350, 57138636, 60524313, 64110604,
    67909396, 71933280, 76195595, 80710468, 85492864, 90558635, 95924571, 101608459, 107629139,
    114006566, 120761880, 127917471, 135497058, 143525763, 152030200, 161038555, 170580690,
    180688231, 191394682, 202735529, 214748365, 227473005, 240951628, 255228910, 270352174,
    286371547, 303340128, 321314161, 340353221, 360520418, 381882595, 404510562, 428479319,
    453868315, 480761704, 509248626, 539423504, 571386356, 605243126, 641106036, 679093957,
    719332803, 761955951, 807104680, 854928639, 905586346, 959245710, 1016084592, 1076291389,
    1140065663, 1207618800, 1279174713, 1354970580, 1435257634, 1520301996, 1610385552, 1705806895,
    1806882308, 1913946816, 2027355295, 2147483648,
];
/// The volume table under the volume lock: entry i =
/// round(SPKR_LEGACY_CEILING_Q31 * 10^(-(127 - i) / 40)).
const _: () = assert!(
    SPKR_LEGACY_VOLUME_Q31[SPKR_VOLUME_MAX as usize] as i64 == SPKR_LEGACY_CEILING_Q31
);
pub(super) const SPKR_LEGACY_VOLUME_Q31: [u32; 128] = [
    0, 760151, 805193, 852903, 903441, 956973, 1013678, 1073742, 1137365, 1204758, 1276145,
    1351761, 1431858, 1516701, 1606571, 1701766, 1802602, 1909413, 2022553, 2142397, 2269342,
    2403809, 2546243, 2697118, 2856932, 3026216, 3205530, 3395470, 3596664, 3809780, 4035523,
    4274643, 4527932, 4796229, 5080423, 5381457, 5700328, 6038094, 6395874, 6774853, 7176288,
    7601510, 8051928, 8529034, 9034412, 9569734, 10136776, 10737418, 11373650, 12047581, 12761445,
    13517609, 14318577, 15167006, 16065708, 17017661, 18026021, 19094130, 20225528, 21423966,
    22693416, 24038085, 25462431, 26971175, 28569318, 30262156, 32055302, 33954698, 35966640,
    38097798, 40355234, 42746432, 45279317, 47962285, 50804230, 53814569, 57003283, 60380940,
    63958736, 67748529, 71762882, 76015100, 80519278, 85290345, 90344115, 95697341, 101367765,
    107374182, 113736503, 120475814, 127614455, 135176087, 143185773, 151670064, 160657080,
    170176611, 180260209, 190941298, 202255281, 214239660, 226934158, 240380852, 254624313,
    269711752, 285693178, 302621563, 320553018, 339546978, 359666402, 380977976, 403552340,
    427464319, 452793173, 479622855, 508042296, 538145694, 570032831, 603809400, 639587356,
    677485290, 717628817, 760150998, 805192776, 852903448, 903441154, 956973408, 1013677647,
    1073741824,
];
/// The component's "registers": the speaker volume, and which ceiling it
/// is below (0: SPKR_LEGACY_CEILING_Q31, 1: SPKR_CEILING_Q31), which
/// macaudio writes (MACAUDIO_SW_GAIN_REG_FULL_SCALE) and no control exposes.
pub(super) const REG_SPKR_VOLUME: u32 = 0;
pub(super) const REG_SPKR_FULL_SCALE: u32 = 1;
/// DECLARE_TLV_DB_SCALE(-6350, 50, 1): a dB scale from -63.50 dB in 0.50 dB
/// steps whose lowest value mutes.
pub(super) static SPKR_VOLUME_TLV: [u32; 4] = [
    bindings::SNDRV_CTL_TLVT_DB_SCALE,
    2 * mem::size_of::<u32>() as u32,
    (-6350i32) as u32,
    50 | bindings::TLV_DB_SCALE_MUTE,
];

/// The float32 bit pattern of `v / 2^31`, built with integer arithmetic (the
/// kernel has no floating point).
pub(super) fn f32_bits_of_q31(v: i32) -> u32 {
    if v == 0 {
        return 0;
    }
    let sign = if v < 0 { 1u32 << 31 } else { 0 };
    let m = v.unsigned_abs();
    // The position of the leading one, 0..=31: |v| / 2^31 = 1.f * 2^(p - 31).
    let p = 31 - m.leading_zeros();
    let exp = (p as i32 - 31 + 127) as u32;
    let mant = if p >= 23 {
        (m >> (p - 23)) & 0x7f_ffff
    } else {
        (m << (23 - p)) & 0x7f_ffff
    };
    sign | (exp << 23) | mant
}

/// One S32 sample -> the float32 word the LEAP consumes, through the volume
/// table (whose top entry is the ceiling).
/// The Q31 gain of @volume below the selected ceiling.
pub(super) fn spkr_gain_q31(full_scale: bool, volume: usize) -> u32 {
    if full_scale {
        SPKR_VOLUME_Q31[volume]
    } else {
        SPKR_LEGACY_VOLUME_Q31[volume]
    }
}

pub(super) fn spkr_f32_bits(sample: i32, gain_q31: u32) -> u32 {
    let scaled = (i64::from(sample) * i64::from(gain_q31)) >> 31; // |scaled| <= SPKR_CEILING_Q31
    f32_bits_of_q31(scaled as i32)
}
