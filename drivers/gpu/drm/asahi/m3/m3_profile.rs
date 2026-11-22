// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Firmware-interface properties, independent of the physical G15 GPU record format.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Profile {
    Legacy,
    Extended,
}

pub(crate) const PARAMS_REQUIRED: u64 = 600;

/// LAB ONLY (J615-GPU2 trial T1, never upstream): set when the loaded firmware is 27.2.0 and the
/// lab build runs it on the Extended path with the t-6637 relocations and zero-safe records.
pub(crate) static LAB_V27: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);

/// Whether the LAB 27.2 trial is active (see [`LAB_V27`]).
pub(crate) fn lab_v27() -> bool {
    LAB_V27.load(core::sync::atomic::Ordering::Relaxed)
}

/// LAB ONLY (J615-GPU-USER U1, never upstream as a knob): the 26B123 queue-info and work record
/// layouts (djdev/g16-272 V26B123: qinfo header 0x80 + scheduling context 0x78; the TA/FS/compute
/// binding generation a u64, so the completion, auxiliary and target fields move +7). The G15
/// Extended (26.6.2) records are byte-identical to G16's V25G83 ones. m3_lab272 bit 0x40000000.
pub(crate) fn lab_records26() -> bool {
    lab_v27() && LAB_U1.load(core::sync::atomic::Ordering::Relaxed) & 0x4000_0000 != 0
}

/// LAB ONLY (J615-GPU-USER U1): the m3_lab272 mode as probe saw it (host tests set it directly).
pub(crate) static LAB_U1: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(0);

/// LAB ONLY (J615-GPU-USER U1): 26B123 device-control numbering by analogy with G16
/// (25G83 0x0f removed => 0x10..0x1b move down by one). m3_lab272 bit 0x80000000.
pub(crate) fn lab_opcodes26() -> bool {
    lab_v27() && LAB_U1.load(core::sync::atomic::Ordering::Relaxed) & 0x8000_0000 != 0
}

/// A 25G83/26.6.2 device-control opcode in the 26B123 numbering when [`lab_opcodes26`] is set.
pub(crate) fn devctl_opcode(op: u32) -> u32 {
    if lab_opcodes26() && (0x10..=0x1b).contains(&op) { op - 1 } else { op }
}

impl Profile {
    pub(crate) const fn firmware_compat(self) -> [u32; 3] {
        match self {
            Self::Legacy => [14, 8, 3],
            Self::Extended => [26, 6, 2],
        }
    }

    /// The firmware-compat the loaded image must report (LAB: 27.2.0 in the trial).
    pub(crate) fn loaded_compat(self) -> [u32; 3] {
        if self == Self::Extended && lab_v27() { [27, 2, 0] } else { self.firmware_compat() }
    }

    pub(crate) const fn hal(self) -> u32 {
        match self {
            Self::Legacy => 0,
            Self::Extended => 200,
        }
    }

    pub(crate) const fn user_end(self) -> u64 {
        match self {
            Self::Legacy => 0x2ff_ffff_8000,
            Self::Extended => (1 << 42) - 2 * 0x4000,
        }
    }

    /// Keep the diagnostic AP/GPU timeline in its established 24 MHz units.
    /// User timestamps and duration calculations retain native firmware units.
    pub(crate) const fn profiler_ticks(self, timestamp: u64) -> u64 {
        match self {
            Self::Legacy => timestamp,
            Self::Extended => (timestamp / 1000) * 24 + (timestamp % 1000) * 24 / 1000,
        }
    }

    pub(crate) fn gpu_duration_ns(self, elapsed: u64) -> Option<u64> {
        match self {
            Self::Legacy => elapsed.checked_mul(1000).map(|value| value / 24),
            Self::Extended => Some(elapsed),
        }
    }

    pub(crate) const fn vm_acknowledged(self, params_bytes: u64, flags: u32) -> bool {
        // Both profiles consume G15 records; the existing VM padding stays zero.
        params_bytes >= PARAMS_REQUIRED && flags == 0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn profiling_uses_one_clock_domain_without_changing_native_durations() {
        for value in [0, 1, 999, 1000, 24_000_000, u64::MAX] {
            assert_eq!(Profile::Legacy.profiler_ticks(value), value);
            assert_eq!(
                Profile::Extended.profiler_ticks(value),
                ((value as u128) * 24 / 1000) as u64
            );
        }
        assert_eq!(Profile::Extended.profiler_ticks(1_000_000_000), 24_000_000);
    }

    #[test]
    fn profile_acknowledgement_is_exact_and_file_query_covers_hal() {
        for profile in [Profile::Legacy, Profile::Extended] {
            let expected = 0;
            for size in [0, 599, 600, 616, u64::MAX] {
                for flags in [0, 1, 2, 3, u32::MAX] {
                    assert_eq!(
                        profile.vm_acknowledged(size, flags),
                        size >= 600 && flags == expected
                    );
                }
            }
        }
    }

    #[test]
    fn firmware_interface_version_does_not_change_physical_identity() {
        assert_eq!(Profile::Legacy.hal(), 0);
        assert_eq!(Profile::Extended.hal(), 200);
        assert_eq!(Profile::Legacy.firmware_compat(), [14, 8, 3]);
        assert_eq!(Profile::Extended.firmware_compat(), [26, 6, 2]);
        assert_eq!(Profile::Extended.user_end(), 0x3ff_ffff_8000);
        assert_eq!(Profile::Legacy.user_end(), 0x2ff_ffff_8000);
    }
    #[test]
    fn native_nanoseconds_are_never_rescaled_as_legacy_ticks() {
        assert_eq!(
            Profile::Extended.gpu_duration_ns(24_000_000),
            Some(24_000_000)
        );
        assert_eq!(
            Profile::Legacy.gpu_duration_ns(24_000_000),
            Some(1_000_000_000)
        );
        assert_eq!(Profile::Extended.gpu_duration_ns(u64::MAX), Some(u64::MAX));
        assert_eq!(Profile::Legacy.gpu_duration_ns(u64::MAX), None);
    }
}

/// LAB ONLY (J615-GPU-USER U1 host tests): turn the 26B123 switches on; returns false (test skips)
/// unless M3_U1=1, so the shared suite never sees the globals change. Run with --test-threads=1.
#[cfg(test)]
pub(crate) fn u1_test_enable(bits: u64) -> bool {
    if std::env::var("M3_U1").is_err() { return false; }
    LAB_V27.store(true, core::sync::atomic::Ordering::Relaxed);
    LAB_U1.store(bits, core::sync::atomic::Ordering::Relaxed);
    true
}
