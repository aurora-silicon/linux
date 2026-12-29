// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! KUnit tests for Apple T8140 AOP audio.
//!
//! Copyright (C) The Asahi Linux Contributors
//! Copyright (C) 2026 The Aurora Silicon Contributors

use crate::aop_spkr::{dmaengine_hw, PCM_PERIOD_BYTES_MIN};
use kernel::{bindings, prelude::*};

use super::{
    copy_str,
    power::{
        has_legacy_admac_pds, map_legacy_dma_err, power_up_with_fallback, run_hpai_close_sequence,
        ServiceUsers,
    },
    protocol::{
        le_u32, le_u64, producer_cursor_matches, producer_position, ProducerReportError,
        LPAI_FRAME_BYTES, LPAI_PERIOD_BYTES, REPORT_MIN_LEN, RING_BYTES,
    },
    speaker::{
        f32_bits_of_q31, spkr_f32_bits, spkr_gain_q31, SPKR_CEILING_Q31, SPKR_LEGACY_CEILING_Q31,
        SPKR_LEGACY_VOLUME_Q31, SPKR_VOLUME_MAX, SPKR_VOLUME_Q31,
    },
};

/// The speaker ceiling and the copy-path conversion are the whole digital
/// protection of the J700 speakers below the engine: check them where they
/// are built, without the hardware.
#[kunit_tests(snd_soc_t8140_aop_audio_speaker)]
mod speaker_tests {
    use super::*;

    /// The dmaengine PCMs advertise mmap-able interleaved access, a 1 MiB buffer and
    /// 256-byte to 64 KiB periods; rates, channels and formats stay zero for the caller.
    #[test]
    fn the_dmaengine_pcm_limits_are_unchanged() {
        let hw = dmaengine_hw();
        assert_eq!(
            hw.info,
            bindings::SNDRV_PCM_INFO_MMAP
                | bindings::SNDRV_PCM_INFO_MMAP_VALID
                | bindings::SNDRV_PCM_INFO_INTERLEAVED
        );
        assert_eq!(hw.formats, 0);
        assert_eq!(hw.subformats, 0);
        assert_eq!(hw.rates, 0);
        assert_eq!((hw.rate_min, hw.rate_max), (0, 0));
        assert_eq!((hw.channels_min, hw.channels_max), (0, 0));
        assert_eq!(hw.buffer_bytes_max, 1024 * 1024);
        assert_eq!(hw.period_bytes_min, 256);
        assert_eq!(hw.period_bytes_max, 0x10000);
        assert_eq!(hw.periods_min, 2);
        assert_eq!(hw.periods_max, 4096);
        assert_eq!(hw.fifo_size, 16);
        assert_eq!(PCM_PERIOD_BYTES_MIN, 256);
    }

    /// macaudio's safe level for the J700 while nothing owns the speakers:
    /// MAX98360A_DB(safe_vol = -20).
    const LOCKED_VOLUME: usize = 87;
    /// 10^(0.5 / 20) in parts per 10^9.
    const HALF_DB_PPB: u128 = 1_059_253_725;
    /// 1.0 as a float32: the amplifier's full scale on the wire.
    const F32_ONE: u32 = 0x3f80_0000;

    /// Under the volume lock the table is the one the lock-only kernels had:
    /// half the full scale at the top, every entry within one LSB of half
    /// the lease's, and 20 dB below it at the locked level.
    #[test]
    fn the_volume_lock_keeps_the_legacy_ceiling() {
        assert_eq!(SPKR_LEGACY_CEILING_Q31, 1 << 30);
        assert_eq!(
            i64::from(spkr_gain_q31(false, SPKR_VOLUME_MAX as usize)),
            SPKR_LEGACY_CEILING_Q31
        );
        assert_eq!(
            i64::from(spkr_gain_q31(true, SPKR_VOLUME_MAX as usize)),
            SPKR_CEILING_Q31
        );
        assert_eq!(f32_bits_of_q31(SPKR_LEGACY_CEILING_Q31 as i32), 0x3f00_0000);
        for i in 0..=SPKR_VOLUME_MAX as usize {
            let half = i64::from(SPKR_VOLUME_Q31[i]) / 2;
            assert!((i64::from(SPKR_LEGACY_VOLUME_Q31[i]) - half).abs() <= 1);
        }
        // 0.05 as a float32 is 0x3d4c_cccd; the conversion truncates
        let locked = spkr_f32_bits(i32::MIN, spkr_gain_q31(false, LOCKED_VOLUME));
        assert!(locked & 0x7fff_ffff <= 0x3d4c_cccd && locked & 0x7fff_ffff > 0x3d4c_cccd - 64);
    }

    #[test]
    fn the_top_of_the_volume_range_is_the_amplifier_full_scale() {
        assert_eq!(
            i64::from(SPKR_VOLUME_Q31[SPKR_VOLUME_MAX as usize]),
            SPKR_CEILING_Q31
        );
        assert_eq!(SPKR_CEILING_Q31, 1 << 31);
        // unity: a full-scale sample at full volume is the float full scale
        assert_eq!(
            spkr_f32_bits(i32::MIN, SPKR_VOLUME_Q31[SPKR_VOLUME_MAX as usize]),
            0x8000_0000 | F32_ONE
        );
    }

    #[test]
    fn the_volume_table_falls_in_half_db_steps_to_mute() {
        assert_eq!(SPKR_VOLUME_Q31[0], 0);
        for i in 2..=SPKR_VOLUME_MAX as usize {
            let (lo, hi) = (
                u128::from(SPKR_VOLUME_Q31[i - 1]),
                u128::from(SPKR_VOLUME_Q31[i]),
            );
            assert!(hi > lo);
            // hi / lo == 10^(0.5/20) to within the table's rounding
            let expect = lo * HALF_DB_PPB / 1_000_000_000;
            assert!(hi.abs_diff(expect) <= 2);
        }
    }

    #[test]
    fn the_locked_level_is_20_db_below_full_scale() {
        let locked = i64::from(SPKR_VOLUME_Q31[LOCKED_VOLUME]);
        // 10 * locked == ceiling to within the table's rounding (0.1 ppm)
        assert!((10 * locked - SPKR_CEILING_Q31).abs() <= 10);
    }

    #[test]
    fn no_sample_at_any_volume_exceeds_the_full_scale() {
        for &gain in SPKR_VOLUME_Q31.iter() {
            for sample in [
                i32::MAX,
                i32::MIN,
                i32::MAX - 1,
                i32::MIN + 1,
                1 << 30,
                -(1 << 30),
                1,
                -1,
                0,
            ] {
                let bits = spkr_f32_bits(sample, gain);
                assert!(bits & 0x7fff_ffff <= F32_ONE);
            }
        }
        // the extremes at full volume: just under and exactly at full scale
        assert_eq!(
            spkr_f32_bits(i32::MAX, SPKR_CEILING_Q31 as u32),
            0x3f7f_ffff
        );
        assert_eq!(
            spkr_f32_bits(i32::MIN, SPKR_CEILING_Q31 as u32),
            0x8000_0000 | F32_ONE
        );
        // and 20 dB down at the locked level
        let locked = spkr_f32_bits(i32::MIN, SPKR_VOLUME_Q31[LOCKED_VOLUME]);
        // 0.1 as a float32 is 0x3dcc_cccd; the conversion truncates
        assert!(locked & 0x7fff_ffff <= 0x3dcc_cccd && locked & 0x7fff_ffff > 0x3dcc_cccd - 64);
    }

    #[test]
    fn the_float_conversion_is_exact_on_powers_of_two() {
        assert_eq!(f32_bits_of_q31(0), 0);
        assert_eq!(f32_bits_of_q31(1 << 29), 0x3e80_0000); // 0.25
        assert_eq!(f32_bits_of_q31(-(1 << 30)), 0xbf00_0000); // -0.5
        assert_eq!(f32_bits_of_q31(1), 0x3000_0000); // 2^-31
        assert_eq!(f32_bits_of_q31(i32::MIN), 0xbf80_0000); // -1.0
    }
}

/// The card and PCM names are copied into ALSA's fixed-size fields from
/// device-tree strings.
#[kunit_tests(snd_soc_t8140_aop_audio_names)]
mod name_tests {
    use super::*;

    #[test]
    fn a_name_that_fits_is_copied_with_its_nul() {
        let mut field = [0xffu8; 16];
        assert!(copy_str(&mut field, c"AppleJ700Mic".to_bytes_with_nul()).is_ok());
        assert_eq!(&field[..13], b"AppleJ700Mic\0");
    }

    #[test]
    fn a_name_longer_than_its_field_is_refused() {
        let mut field = [0u8; 16];
        let long = c"AppleJ700LongerChassisMic".to_bytes_with_nul();
        assert!(copy_str(&mut field, long).is_err());
        assert_eq!(field, [0u8; 16]);
    }
}

#[kunit_tests(snd_soc_t8140_aop_audio_parser)]
mod parser_tests {
    use super::*;

    #[test]
    fn short_reply_fields_are_rejected() {
        let data = [0u8; REPORT_MIN_LEN];
        for len in 0..4 {
            assert_eq!(le_u32(&data[..len], 0), Err(EINVAL));
        }
        for len in 0..8 {
            assert_eq!(le_u64(&data[..len], 0), Err(EINVAL));
        }
        for len in 0..REPORT_MIN_LEN {
            assert_eq!(le_u64(&data[..len], 0x60), Err(EINVAL));
        }
    }

    #[test]
    fn unaligned_fields_at_the_end_of_a_reply_are_decoded() {
        let data = [0xff, 1, 2, 3, 4, 5, 6, 7, 8];
        assert_eq!(le_u32(&data, 5), Ok(0x0807_0605));
        assert_eq!(le_u64(&data, 1), Ok(0x0807_0605_0403_0201));
        assert_eq!(le_u32(&data, 6), Err(EINVAL));
        assert_eq!(le_u64(&data, 2), Err(EINVAL));
    }

    fn producer_report(count: u64, cursor: u64) -> [u8; REPORT_MIN_LEN] {
        let mut report = [0u8; REPORT_MIN_LEN];
        report[0x40..0x48].copy_from_slice(&count.to_le_bytes());
        report[0x60..0x68].copy_from_slice(&cursor.to_le_bytes());
        report
    }

    #[test]
    fn short_producer_reports_are_rejected() {
        let report = producer_report(3199, LPAI_PERIOD_BYTES as u64);
        for len in 0..REPORT_MIN_LEN {
            assert_eq!(
                producer_position(&report[..len]),
                Err(ProducerReportError::Short)
            );
        }
        assert_eq!(
            producer_position(&report),
            Ok((LPAI_PERIOD_BYTES as u64, LPAI_PERIOD_BYTES as u64))
        );
    }

    #[test]
    fn overflowing_producer_positions_are_rejected() {
        for count in [u64::MAX, u64::MAX / LPAI_FRAME_BYTES as u64] {
            assert_eq!(
                producer_position(&producer_report(count, 0)),
                Err(ProducerReportError::Overflow)
            );
        }
        let count = u64::MAX / LPAI_FRAME_BYTES as u64 - 1;
        assert_eq!(
            producer_position(&producer_report(count, 0)),
            Ok(((count + 1) * LPAI_FRAME_BYTES as u64, 0))
        );
    }

    #[test]
    fn producer_cursors_must_match_the_owned_ring() {
        assert!(producer_cursor_matches(RING_BYTES as u64, 0, RING_BYTES));
        assert!(producer_cursor_matches(
            RING_BYTES as u64 + 8,
            8,
            RING_BYTES
        ));
        assert!(!producer_cursor_matches(8, 8, 0));
        assert!(!producer_cursor_matches(
            8,
            RING_BYTES as u64 + 8,
            RING_BYTES
        ));
        assert!(!producer_cursor_matches(8, u64::MAX, RING_BYTES));
        assert!(!producer_cursor_matches(8, 7, RING_BYTES));
    }

    #[test]
    fn direct_power_up_skips_fabric_raise() {
        let mut raised = false;
        let res = power_up_with_fallback(
            || Ok(()),
            || {
                raised = true;
                Ok(())
            },
        );
        assert_eq!(res, Ok(()));
        assert!(!raised);
    }

    #[test]
    fn timed_out_power_up_falls_back_to_fabric_raise() {
        let mut raised = false;
        let res = power_up_with_fallback(
            || Err(ETIMEDOUT),
            || {
                raised = true;
                Ok(())
            },
        );
        assert_eq!(res, Ok(()));
        assert!(raised);

        let mut raised_err = false;
        let res: Result = power_up_with_fallback(
            || Err(ETIMEDOUT),
            || {
                raised_err = true;
                Err(EIO)
            },
        );
        assert_eq!(res, Err(EIO));
        assert!(raised_err);
    }

    #[test]
    fn non_timeout_power_up_error_does_not_raise_fabric() {
        for err in [ENODEV, EINVAL, EIO] {
            let mut raised = false;
            let res = power_up_with_fallback(
                || Err(err),
                || {
                    raised = true;
                    Ok(())
                },
            );
            assert_eq!(res, Err(err));
            assert!(!raised);
        }
    }

    #[test]
    fn service_users_raises_on_first_and_idles_on_last() {
        use core::cell::Cell;

        let raises = Cell::new(0u32);
        let idles = Cell::new(0u32);
        let mut users = ServiceUsers::new();

        // Unbalanced put on zero is a no-op and never requests `idle`.
        assert!(!users.put(|| idles.set(idles.get() + 1)));
        assert_eq!(idles.get(), 0);

        // Failed initial raise leaves the count at zero so a later open retries.
        assert_eq!(
            users.get(|| {
                raises.set(raises.get() + 1);
                Err(EIO)
            }),
            Err(EIO)
        );
        assert_eq!(raises.get(), 1);
        assert_eq!(users.count, 0);

        // First holder raises `pw0 `; nested holders reuse it.
        assert_eq!(
            users.get(|| {
                raises.set(raises.get() + 1);
                Ok(())
            }),
            Ok(true)
        );
        assert_eq!(
            users.get(|| {
                raises.set(raises.get() + 1);
                Ok(())
            }),
            Ok(false)
        );
        assert_eq!(raises.get(), 2);
        assert_eq!(users.count, 2);

        // Intermediate put keeps the fabric up; final put drops to `idle`.
        assert!(users.put(|| idles.set(idles.get() + 1)));
        assert_eq!(idles.get(), 0);
        assert_eq!(users.count, 1);

        assert!(users.put(|| idles.set(idles.get() + 1)));
        assert_eq!(idles.get(), 1);
        assert_eq!(users.count, 0);

        // Subsequent open raises `pw0 ` again.
        assert_eq!(
            users.get(|| {
                raises.set(raises.get() + 1);
                Ok(())
            }),
            Ok(true)
        );
        assert_eq!(raises.get(), 3);
    }

    #[test]
    fn legacy_admac_pds_detected_when_any_optional_slot_missing() {
        assert!(!has_legacy_admac_pds(true, true, true));
        assert!(has_legacy_admac_pds(false, false, false));
        assert!(has_legacy_admac_pds(false, true, true));
        assert!(has_legacy_admac_pds(true, false, true));
        assert!(has_legacy_admac_pds(true, true, false));
    }

    #[test]
    fn legacy_dma_enodev_maps_to_timeout_only_on_direct_attempt() {
        // Legacy DTB direct attempt translates ENODEV -> ETIMEDOUT so
        // power_up_with_fallback retries once inside with_fabric_raised().
        assert_eq!(map_legacy_dma_err(ENODEV, true, false), ETIMEDOUT);

        // Raised retry (log_timeout == true) keeps ENODEV so a genuinely
        // missing DMA channel still logs and fails with ENODEV.
        assert_eq!(map_legacy_dma_err(ENODEV, true, true), ENODEV);

        // Modern DTBs where aop_audio owns the ADMAC leaf directly never mask
        // ENODEV as a fabric timeout.
        assert_eq!(map_legacy_dma_err(ENODEV, false, false), ENODEV);
        assert_eq!(map_legacy_dma_err(ENODEV, false, true), ENODEV);

        // Non-ENODEV errors are preserved untouched in all modes.
        for err in [ETIMEDOUT, EPROBE_DEFER, EBUSY, EINVAL, EIO] {
            for legacy in [false, true] {
                for log_timeout in [false, true] {
                    assert_eq!(map_legacy_dma_err(err, legacy, log_timeout), err);
                }
            }
        }

        // End-to-end with power_up_with_fallback: legacy direct ENODEV triggers
        // one raised retry, and a second ENODEV on that raised retry surfaces.
        let mut raised = false;
        let res: Result = power_up_with_fallback(
            || Err(map_legacy_dma_err(ENODEV, true, false)),
            || {
                raised = true;
                Ok(())
            },
        );
        assert_eq!(res, Ok(()));
        assert!(raised);

        let mut raised_fail = false;
        let res: Result = power_up_with_fallback(
            || Err(map_legacy_dma_err(ENODEV, true, false)),
            || {
                raised_fail = true;
                Err(map_legacy_dma_err(ENODEV, true, true))
            },
        );
        assert_eq!(res, Err(ENODEV));
        assert!(raised_fail);
    }

    #[test]
    fn hpai_close_stops_stream_before_dma_and_idles_cout_last() {
        use core::cell::Cell;

        let order = Cell::new([0u8; 5]);
        let n = Cell::new(0usize);
        let gate_stopped = Cell::new(None);
        let push = |step: u8| {
            let mut arr = order.get();
            let idx = n.get();
            arr[idx] = step;
            order.set(arr);
            n.set(idx + 1);
        };

        let ret = run_hpai_close_sequence(
            || {
                push(1);
                true
            },
            || {
                push(2);
                -5
            },
            || push(3),
            || push(4),
            |stopped| {
                push(5);
                gate_stopped.set(Some(stopped));
            },
        );
        assert_eq!(ret, -5);
        assert_eq!(n.get(), 5);
        assert_eq!(order.get(), [1, 2, 3, 4, 5]);
        assert_eq!(gate_stopped.get(), Some(true));

        // A failed `pw0 ` stop still finishes teardown and keeps the privacy
        // indicator held by forwarding `stopped = false`.
        let mut failed_stopped = None;
        let ret = run_hpai_close_sequence(
            || false,
            || 0,
            || {},
            || {},
            |stopped| failed_stopped = Some(stopped),
        );
        assert_eq!(ret, 0);
        assert_eq!(failed_stopped, Some(false));
    }

    #[test]
    fn hpai_close_keeps_cout_up_until_leaves_drop_and_shares_jack_refcount() {
        use core::cell::Cell;

        let cout_up = Cell::new(false);
        let hpai_up = Cell::new(false);
        let mut cout = ServiceUsers::new();
        let mut hpai = ServiceUsers::new();

        // Standalone hpai open/close: cout must still be awake when hpai's
        // leaves (including audio_leap_mca under audio_p) power down, then
        // return to idle last.
        assert_eq!(
            cout.get(|| {
                cout_up.set(true);
                Ok(())
            }),
            Ok(true)
        );
        assert_eq!(
            hpai.get(|| {
                assert!(cout_up.get());
                hpai_up.set(true);
                Ok(())
            }),
            Ok(true)
        );

        let mut leaf_saw_cout_up = false;
        let ret = run_hpai_close_sequence(
            || true,
            || {
                assert!(cout_up.get());
                assert!(hpai_up.get());
                0
            },
            || {
                leaf_saw_cout_up = cout_up.get();
                assert!(hpai_up.get());
                assert!(hpai.put(|| hpai_up.set(false)));
            },
            || {
                assert!(!hpai_up.get());
                assert!(cout.put(|| cout_up.set(false)));
            },
            |stopped| assert!(stopped),
        );
        assert_eq!(ret, 0);
        assert!(leaf_saw_cout_up);
        assert!(!hpai_up.get());
        assert!(!cout_up.get());

        // Concurrent jack playback + hpai: closing hpai decrements cout without
        // idling it while jack playback still holds its reference.
        assert_eq!(
            cout.get(|| {
                cout_up.set(true);
                Ok(())
            }),
            Ok(true)
        );
        assert_eq!(cout.get(|| Err(EBUSY)), Ok(false));
        assert_eq!(
            hpai.get(|| {
                hpai_up.set(true);
                Ok(())
            }),
            Ok(true)
        );

        run_hpai_close_sequence(
            || true,
            || (),
            || {
                assert!(cout_up.get());
                assert!(hpai.put(|| hpai_up.set(false)));
            },
            || {
                assert!(cout.put(|| cout_up.set(false)));
            },
            |stopped| assert!(stopped),
        );
        assert!(!hpai_up.get());
        assert!(cout_up.get());
        assert_eq!(cout.count, 1);

        assert!(cout.put(|| cout_up.set(false)));
        assert!(!cout_up.get());
        assert_eq!(cout.count, 0);
    }
}
