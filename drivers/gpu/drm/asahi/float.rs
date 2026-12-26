// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Basic soft floating-point support
//!
//! The GPU firmware requires a large number of power-related configuration values, many of which
//! are IEEE 754 32-bit floating point values. These values change not only between GPU/SoC
//! variants, but also between specific hardware platforms using these SoCs, so they must be
//! derived from device tree properties. There are many redundant values computed from the same
//! inputs with simple add/sub/mul/div calculations, plus a few values that are actually specific
//! to each individual device depending on its binning and fused voltage configuration, so it
//! doesn't make sense to store the final values to be passed to the firmware in the device tree.
//!
//! Therefore, we need a way to perform floating-point calculations in the kernel.
//!
//! Using the actual FPU from kernel mode is asking for trouble, since there is no way to bound
//! the execution of FPU instructions to a controlled section of code without outright putting it
//! in its own compilation unit, which is quite painful for Rust. Since these calculations only
//! have to happen at initialization time and there is no need for performance, let's use a simple
//! software float implementation instead.
//!
//! This implementation makes no attempt to be fully IEEE754 compliant, but it's good enough and
//! gives bit-identical results to macOS in the vast majority of cases, with one or two exceptions
//! related to slightly non-compliant rounding.

use core::ops;
use kernel::{
    of,
    prelude::*, //
};

/// An IEEE754-compatible floating point number implemented in software.
#[derive(Default, Debug, Copy, Clone)]
#[repr(transparent)]
pub(crate) struct F32(u32);

// SAFETY: F32 is a transparent repr of `u32` and therefore zeroable
unsafe impl Zeroable for F32 {}

#[derive(Default, Debug, Copy, Clone)]
struct F32U {
    sign: bool,
    exp: i32,
    frac: i64,
    nan: bool,
}

impl F32 {
    /// Convert a raw 32-bit representation into an F32
    pub(crate) const fn from_bits(u: u32) -> F32 {
        F32(u)
    }

    /// Convert to the raw IEEE 754 bits.
    pub(crate) const fn to_bits(self) -> u32 {
        self.0
    }

    // Convert a `f32` value into an F32
    //
    // This must ONLY be used in const context. Use the `f32!{}` macro to do it safely.
    #[doc(hidden)]
    pub(crate) const fn from_f32(v: f32) -> F32 {
        F32(v.to_bits())
    }

    const fn unpack(&self) -> F32U {
        let sign = self.0 & (1 << 31) != 0;
        let exp_bits = (self.0 >> 23) & 0xff;
        let mant = self.0 & 0x7fffff;
        if exp_bits == 0xff && mant != 0 {
            return F32U::NAN;
        }
        F32U {
            sign,
            exp: exp_bits as i32 - 127,
            frac: ((mant | 0x800000) as i64) << 9,
            nan: false,
        }
        .norm()
    }
}

/// Safely construct an `F32` out of a constant floating-point value.
///
/// This ensures that the conversion happens in const context, so no floating point operations are
/// emitted.
#[macro_export]
macro_rules! f32 {
    ([$($val:expr),*]) => {{
        [$(f32!($val)),*]
    }};
    ($val:expr) => {{
        const _K: $crate::float::F32 = $crate::float::F32::from_f32($val);
        _K
    }};
}

impl ops::Neg for F32 {
    type Output = F32;

    fn neg(self) -> F32 {
        F32(self.0 ^ (1 << 31))
    }
}

impl ops::Add<F32> for F32 {
    type Output = F32;

    fn add(self, rhs: F32) -> F32 {
        self.unpack().add(rhs.unpack()).pack()
    }
}

impl ops::Sub<F32> for F32 {
    type Output = F32;

    fn sub(self, rhs: F32) -> F32 {
        self.unpack().add((-rhs).unpack()).pack()
    }
}

impl ops::Mul<F32> for F32 {
    type Output = F32;

    fn mul(self, rhs: F32) -> F32 {
        self.unpack().mul(rhs.unpack()).pack()
    }
}

impl ops::Div<F32> for F32 {
    type Output = F32;

    fn div(self, rhs: F32) -> F32 {
        self.unpack().div(rhs.unpack()).pack()
    }
}

macro_rules! from_ints {
    ($u:ty, $i:ty) => {
        impl From<$i> for F32 {
            fn from(v: $i) -> F32 {
                F32U::from_i64(i64::from(v)).pack()
            }
        }
        impl From<$u> for F32 {
            fn from(v: $u) -> F32 {
                F32U::from_u64(u64::from(v)).pack()
            }
        }
    };
}

from_ints!(u8, i8);
from_ints!(u16, i16);
from_ints!(u32, i32);
from_ints!(u64, i64);

impl F32U {
    const INFINITY: F32U = f32!(f32::INFINITY).unpack();
    const NEG_INFINITY: F32U = f32!(f32::NEG_INFINITY).unpack();
    const NAN: F32U = F32U {
        sign: false,
        exp: 0,
        frac: 0,
        nan: true,
    };

    const fn zero(sign: bool) -> F32U {
        F32U {
            sign,
            exp: 0,
            frac: 0,
            nan: false,
        }
    }

    const fn inf(sign: bool) -> F32U {
        if sign {
            F32U::NEG_INFINITY
        } else {
            F32U::INFINITY
        }
    }

    fn from_i64(v: i64) -> F32U {
        let mut out = F32U::from_u64(v.unsigned_abs());
        out.sign = v < 0;
        out
    }

    fn from_u64(mut v: u64) -> F32U {
        let mut exp = 32;
        if v >= (1 << 63) {
            let sticky = v & 1;
            exp = 33;
            v = (v >> 1) | sticky;
        }
        F32U {
            sign: false,
            exp,
            frac: v as i64,
            nan: false,
        }
        .norm()
    }

    fn shr(&mut self, shift: i32) {
        if shift > 63 {
            self.exp = 0;
            self.frac = 0;
        } else {
            self.frac >>= shift;
        }
    }

    fn align(a: &mut F32U, b: &mut F32U) {
        if a.exp > b.exp {
            b.shr(a.exp - b.exp);
            b.exp = a.exp;
        } else {
            a.shr(b.exp - a.exp);
            a.exp = b.exp;
        }
    }

    fn mul(self, other: F32U) -> F32U {
        if self.nan || other.nan {
            return F32U::NAN;
        }
        let sign = self.sign != other.sign;
        if (self.is_inf() && other.is_zero()) || (self.is_zero() && other.is_inf()) {
            return F32U::NAN;
        }
        if self.is_inf() || other.is_inf() {
            return F32U::inf(sign);
        }
        if self.is_zero() || other.is_zero() {
            return F32U::zero(sign);
        }
        F32U {
            sign,
            exp: self.exp + other.exp,
            frac: ((self.frac >> 8) * (other.frac >> 8)) >> 16,
            nan: false,
        }
    }

    fn div(self, other: F32U) -> F32U {
        if self.nan || other.nan {
            return F32U::NAN;
        }
        let sign = self.sign != other.sign;
        if other.is_zero() {
            if self.is_zero() {
                return F32U::NAN;
            }
            return F32U::inf(sign);
        }
        if self.is_inf() {
            if other.is_inf() {
                return F32U::NAN;
            }
            return F32U::inf(sign);
        }
        if other.is_inf() || self.is_zero() {
            return F32U::zero(sign);
        }
        F32U {
            sign,
            exp: self.exp - other.exp,
            frac: ((self.frac << 24) / (other.frac >> 8)),
            nan: false,
        }
    }

    fn add(mut self, mut other: F32U) -> F32U {
        if self.nan || other.nan {
            return F32U::NAN;
        }
        if self.is_inf() || other.is_inf() {
            if self.is_inf() && other.is_inf() && self.sign != other.sign {
                return F32U::NAN;
            }
            return if self.is_inf() { self } else { other };
        }
        if self.is_zero() && other.is_zero() {
            return F32U::zero(self.sign && other.sign);
        }
        if self.is_zero() {
            return other;
        }
        if other.is_zero() {
            return self;
        }
        F32U::align(&mut self, &mut other);
        if self.sign == other.sign {
            self.frac += other.frac;
        } else {
            self.frac -= other.frac;
        }
        if self.frac < 0 {
            self.sign = !self.sign;
            self.frac = -self.frac;
        } else if self.frac == 0 {
            self.sign = false;
        }
        self
    }

    const fn norm(mut self) -> F32U {
        if self.nan {
            return F32U::NAN;
        }
        let lz = self.frac.leading_zeros() as i32;
        if lz > 31 {
            self.frac <<= lz - 31;
            self.exp -= lz - 31;
        } else if lz < 31 {
            self.frac >>= 31 - lz;
            self.exp += 31 - lz;
        }

        if self.is_zero() {
            return F32U::zero(self.sign);
        }
        self
    }

    const fn is_zero(&self) -> bool {
        !self.nan && (self.frac == 0 || self.exp < -126)
    }

    const fn is_inf(&self) -> bool {
        !self.nan && self.exp > 127
    }

    const fn pack(mut self) -> F32 {
        if self.nan {
            return f32!(f32::NAN);
        }
        self = self.norm();
        if !self.is_zero() && !self.is_inf() {
            self.frac += 0x100;
            self = self.norm();
        }

        if self.is_inf() {
            if self.sign {
                return f32!(f32::NEG_INFINITY);
            } else {
                return f32!(f32::INFINITY);
            }
        } else if self.is_zero() {
            if self.sign {
                return f32!(-0.0);
            } else {
                return f32!(0.0);
            }
        }

        F32(if self.sign { 1u32 << 31 } else { 0u32 }
            | ((self.exp + 127) as u32) << 23
            | ((self.frac >> 9) & 0x7fffff) as u32)
    }
}

impl<'a> TryFrom<of::Property<'a>> for F32 {
    type Error = Error;

    fn try_from(p: of::Property<'_>) -> core::result::Result<F32, Self::Error> {
        let bits: u32 = p.try_into()?;
        Ok(F32::from_bits(bits))
    }
}

impl of::PropertyUnit for F32 {
    const UNIT_SIZE: usize = 4;

    fn from_bytes(data: &[u8]) -> Result<Self> {
        Ok(F32::from_bits(<u32 as of::PropertyUnit>::from_bytes(data)?))
    }
}

#[kunit_tests(asahi_float)]
mod tests {
    use super::*;

    fn is_nan_bits(bits: u32) -> bool {
        (bits & 0x7f80_0000) == 0x7f80_0000 && (bits & 0x007f_ffff) != 0
    }

    fn assert_close_bits(actual: F32, expected: F32, max_ulp: u32) {
        let a = actual.to_bits();
        let e = expected.to_bits();
        assert_eq!(a >> 31, e >> 31);
        assert!(a.abs_diff(e) <= max_ulp);
    }

    #[test]
    fn from_u64_and_i64_edge_cases() {
        assert_eq!(F32::from(0u64).to_bits(), f32!(0.0).to_bits());
        assert_eq!(F32::from(1u64).to_bits(), f32!(1.0).to_bits());
        assert_eq!(F32::from(1u64 << 62).to_bits(), f32!((1u64 << 62) as f32).to_bits());
        assert_eq!(F32::from(1u64 << 63).to_bits(), f32!((1u64 << 63) as f32).to_bits());
        assert_eq!(F32::from(u64::MAX).to_bits(), f32!(u64::MAX as f32).to_bits());

        assert_eq!(F32::from(0i64).to_bits(), f32!(0.0).to_bits());
        assert_eq!(F32::from(-1i64).to_bits(), f32!(-1.0).to_bits());
        assert_eq!(F32::from(i64::MIN).to_bits(), f32!(i64::MIN as f32).to_bits());
        assert_eq!(F32::from(i64::MAX).to_bits(), f32!(i64::MAX as f32).to_bits());
        assert_eq!(F32::from(i32::MIN).to_bits(), f32!(i32::MIN as f32).to_bits());
        assert_eq!(F32::from(u32::MAX).to_bits(), f32!(u32::MAX as f32).to_bits());
    }

    #[test]
    fn add_with_zero_preserves_small_values_and_signs() {
        let small = f32!(1e-12);
        let tiny = f32!(f32::MIN_POSITIVE);

        assert_eq!((f32!(0.0) + small).to_bits(), small.to_bits());
        assert_eq!((small + f32!(0.0)).to_bits(), small.to_bits());
        assert_eq!((f32!(0.0) + tiny).to_bits(), tiny.to_bits());
        assert_eq!((tiny + f32!(0.0)).to_bits(), tiny.to_bits());
        assert_eq!((f32!(-0.0) + (-tiny)).to_bits(), (-tiny).to_bits());

        assert_eq!((f32!(0.0) + f32!(0.0)).to_bits(), f32!(0.0).to_bits());
        assert_eq!((f32!(0.0) + f32!(-0.0)).to_bits(), f32!(0.0).to_bits());
        assert_eq!((f32!(-0.0) + f32!(0.0)).to_bits(), f32!(0.0).to_bits());
        assert_eq!((f32!(-0.0) + f32!(-0.0)).to_bits(), f32!(-0.0).to_bits());
        assert_eq!((f32!(-1.5) + f32!(1.5)).to_bits(), f32!(0.0).to_bits());

        assert!(is_nan_bits((f32!(f32::INFINITY) + f32!(f32::NEG_INFINITY)).to_bits()));
    }

    #[test]
    fn div_handles_signs_zero_and_infinities() {
        assert_eq!(
            (f32!(-2.0) / f32!(-0.0)).to_bits(),
            f32!(f32::INFINITY).to_bits()
        );
        assert_eq!(
            (f32!(2.0) / f32!(-0.0)).to_bits(),
            f32!(f32::NEG_INFINITY).to_bits()
        );
        assert_eq!(
            (f32!(-2.0) / f32!(0.0)).to_bits(),
            f32!(f32::NEG_INFINITY).to_bits()
        );
        assert!(is_nan_bits((f32!(0.0) / f32!(0.0)).to_bits()));

        assert_eq!(
            (f32!(f32::MAX) / f32!(f32::INFINITY)).to_bits(),
            f32!(0.0).to_bits()
        );
        assert_eq!(
            (f32!(-2.0) / f32!(f32::INFINITY)).to_bits(),
            f32!(-0.0).to_bits()
        );
        assert_eq!(
            (f32!(-2.0) / f32!(f32::NEG_INFINITY)).to_bits(),
            f32!(0.0).to_bits()
        );
        assert_eq!(
            (f32!(f32::INFINITY) / f32!(-2.0)).to_bits(),
            f32!(f32::NEG_INFINITY).to_bits()
        );
        assert!(is_nan_bits((f32!(f32::INFINITY) / f32!(f32::INFINITY)).to_bits()));
        assert!(is_nan_bits((f32!(f32::INFINITY) / f32!(f32::NEG_INFINITY)).to_bits()));
        assert!(is_nan_bits((f32!(0.0) * f32!(f32::INFINITY)).to_bits()));
    }

    #[test]
    fn arithmetic_operations_match_ieee754() {
        assert_close_bits(f32!(1.123) + f32!(7.567), f32!(1.123 + 7.567), 1);
        assert_close_bits(f32!(1.123) - f32!(7.567), f32!(1.123 - 7.567), 1);
        assert_close_bits(f32!(1.123) * f32!(7.567), f32!(1.123 * 7.567), 2);
        assert_close_bits(f32!(7.567) / f32!(1.123), f32!(7.567 / 1.123), 2);

        assert_close_bits(f32!(1000.123) + f32!(0.001), f32!(1000.123 + 0.001), 1);
        assert_close_bits(f32!(-1.123) * f32!(-7.567), f32!(-1.123 * -7.567), 2);
        assert_close_bits(f32!(f32::MAX) / f32!(2.0), f32!(f32::MAX / 2.0), 1);
        assert_close_bits(f32!(f32::MIN_POSITIVE) * f32!(2.0), f32!(f32::MIN_POSITIVE * 2.0), 1);
        assert_eq!((f32!(f32::MAX) * f32!(2.0)).to_bits(), f32!(f32::INFINITY).to_bits());
    }
}
