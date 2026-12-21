//! Fixed-point decimal values. Prices and sizes are never stored as `f64`.
//!
//! Every value is an `i64` mantissa at a fixed scale of 10^-[`SCALE_DECIMALS`].
//! 8 decimals covers the finest tick or lot size on the venues we record (1e-8 BTC),
//! and leaves headroom up to ~9.2e10 in whole units.

use std::fmt;

/// Decimal places held by every [`Price`] and [`Size`].
pub const SCALE_DECIMALS: u32 = 8;
/// 10^[`SCALE_DECIMALS`].
pub const SCALE: i64 = 100_000_000;

/// Error parsing a decimal string into a fixed-point mantissa.
#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum FixedError {
    #[error("empty decimal string")]
    Empty,
    #[error("invalid character in decimal {0:?}")]
    InvalidChar(String),
    #[error("decimal {0:?} has nonzero digits finer than 1e-{SCALE_DECIMALS}")]
    PrecisionLoss(String),
    #[error("decimal {0:?} overflows the fixed-point range")]
    Overflow(String),
}

/// Parse a decimal string ("45285.2", "0.00100000", "1e-7", "-3") into a mantissa at
/// [`SCALE_DECIMALS`]. The conversion is exact or it fails; it never rounds.
pub fn parse_fixed(input: &str) -> Result<i64, FixedError> {
    let s = input.trim();
    if s.is_empty() {
        return Err(FixedError::Empty);
    }
    let err_char = || FixedError::InvalidChar(input.to_owned());
    let overflow = || FixedError::Overflow(input.to_owned());

    let (neg, body) = match s.as_bytes()[0] {
        b'-' => (true, &s[1..]),
        b'+' => (false, &s[1..]),
        _ => (false, s),
    };
    let (mantissa, exp) = match body.find(['e', 'E']) {
        Some(i) => {
            let e: i32 = body[i + 1..].parse().map_err(|_| err_char())?;
            (&body[..i], e)
        }
        None => (body, 0),
    };
    let (int_part, frac_part) = match mantissa.find('.') {
        Some(i) => (&mantissa[..i], &mantissa[i + 1..]),
        None => (mantissa, ""),
    };
    if int_part.is_empty() && frac_part.is_empty() {
        return Err(err_char());
    }

    // value = digits * 10^(exp - frac_len); we want value * 10^SCALE_DECIMALS.
    let mut digits: i128 = 0;
    let mut significant = 0usize;
    for b in int_part.bytes().chain(frac_part.bytes()) {
        if !b.is_ascii_digit() {
            return Err(err_char());
        }
        if digits != 0 || b != b'0' {
            significant += 1;
        }
        if significant > 36 {
            return Err(overflow());
        }
        digits = digits * 10 + i128::from(b - b'0');
    }
    let frac_len = i32::try_from(frac_part.len()).map_err(|_| overflow())?;
    let shift = exp
        .checked_sub(frac_len)
        .and_then(|v| v.checked_add(SCALE_DECIMALS as i32))
        .ok_or_else(overflow)?;

    let scaled = if shift >= 0 {
        if digits == 0 {
            0
        } else {
            let mul = 10i128
                .checked_pow(shift.unsigned_abs())
                .ok_or_else(overflow)?;
            digits.checked_mul(mul).ok_or_else(overflow)?
        }
    } else {
        let div = match 10i128.checked_pow(shift.unsigned_abs()) {
            Some(d) => d,
            // Dividing by more than 10^38: only an exact zero survives.
            None if digits == 0 => 1,
            None => return Err(FixedError::PrecisionLoss(input.to_owned())),
        };
        if digits % div != 0 {
            return Err(FixedError::PrecisionLoss(input.to_owned()));
        }
        digits / div
    };
    let signed = if neg { -scaled } else { scaled };
    i64::try_from(signed).map_err(|_| overflow())
}

/// Write a mantissa as a plain decimal with trailing zeros trimmed ("45285.2").
fn fmt_fixed(v: i64, f: &mut fmt::Formatter<'_>) -> fmt::Result {
    let neg = v < 0;
    let abs = v.unsigned_abs();
    let int = abs / SCALE as u64;
    let frac = abs % SCALE as u64;
    if neg {
        f.write_str("-")?;
    }
    if frac == 0 {
        write!(f, "{int}")
    } else {
        let s = format!("{frac:08}");
        write!(f, "{int}.{}", s.trim_end_matches('0'))
    }
}

macro_rules! fixed_type {
    ($name:ident, $doc:literal) => {
        #[doc = $doc]
        #[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Default)]
        pub struct $name(pub i64);

        impl $name {
            pub const ZERO: Self = Self(0);

            /// Parse an exact decimal string. See [`parse_fixed`].
            pub fn parse(s: &str) -> Result<Self, FixedError> {
                parse_fixed(s).map(Self)
            }

            /// Raw mantissa at [`SCALE_DECIMALS`].
            pub const fn raw(self) -> i64 {
                self.0
            }

            pub const fn is_zero(self) -> bool {
                self.0 == 0
            }
        }

        impl fmt::Display for $name {
            fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
                fmt_fixed(self.0, f)
            }
        }
    };
}

fixed_type!(Price, "Price at fixed scale 1e-8.");
fixed_type!(
    Size,
    "Absolute size resting at a price level, fixed scale 1e-8. Zero removes the level."
);

#[cfg(test)]
mod tests {
    use super::*;
    use proptest::prelude::*;

    #[test]
    fn parses_plain_decimals() {
        assert_eq!(parse_fixed("45285.2"), Ok(4_528_520_000_000));
        assert_eq!(parse_fixed("0.00100000"), Ok(100_000));
        assert_eq!(parse_fixed("8477"), Ok(847_700_000_000));
        assert_eq!(parse_fixed("0"), Ok(0));
        assert_eq!(parse_fixed(".5"), Ok(50_000_000));
        assert_eq!(parse_fixed("5."), Ok(500_000_000));
        assert_eq!(parse_fixed("-1.25"), Ok(-125_000_000));
    }

    #[test]
    fn parses_exponents() {
        assert_eq!(parse_fixed("1e-8"), Ok(1));
        assert_eq!(parse_fixed("1.0E-7"), Ok(10));
        assert_eq!(parse_fixed("1.5e3"), Ok(150_000_000_000));
        assert_eq!(parse_fixed("0e-99"), Ok(0));
    }

    #[test]
    fn trailing_zeros_beyond_scale_are_fine() {
        assert_eq!(parse_fixed("0.1234567800000"), Ok(12_345_678));
    }

    #[test]
    fn rejects_bad_input() {
        assert!(matches!(parse_fixed(""), Err(FixedError::Empty)));
        assert!(matches!(parse_fixed("."), Err(FixedError::InvalidChar(_))));
        assert!(matches!(
            parse_fixed("1.2.3"),
            Err(FixedError::InvalidChar(_))
        ));
        assert!(matches!(
            parse_fixed("abc"),
            Err(FixedError::InvalidChar(_))
        ));
        assert!(matches!(
            parse_fixed("0.000000001"),
            Err(FixedError::PrecisionLoss(_))
        ));
        assert!(matches!(
            parse_fixed("1e-99"),
            Err(FixedError::PrecisionLoss(_))
        ));
        assert!(matches!(
            parse_fixed("99999999999999"),
            Err(FixedError::Overflow(_))
        ));
        assert!(matches!(parse_fixed("1e400"), Err(FixedError::Overflow(_))));
    }

    #[test]
    fn display_trims_trailing_zeros() {
        assert_eq!(Price(4_528_520_000_000).to_string(), "45285.2");
        assert_eq!(Size(100_000).to_string(), "0.001");
        assert_eq!(Price(847_700_000_000).to_string(), "8477");
        assert_eq!(Price(-125_000_000).to_string(), "-1.25");
    }

    proptest! {
        #[test]
        fn display_parse_round_trip(v in any::<i64>()) {
            let p = Price(v);
            prop_assert_eq!(Price::parse(&p.to_string()), Ok(p));
        }

        #[test]
        fn parse_never_panics(s in "\\PC{0,40}") {
            let _ = parse_fixed(&s);
        }

        #[test]
        fn parse_numeric_strings_never_panics(s in "[-+]?[0-9]{0,30}(\\.[0-9]{0,30})?([eE][-+]?[0-9]{1,4})?") {
            let _ = parse_fixed(&s);
        }
    }
}
