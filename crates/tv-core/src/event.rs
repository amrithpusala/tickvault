//! The normalized order book event every feed is converted into.

use std::fmt;

use crate::fixed::{Price, Size};

/// Venue the event came from. The discriminant is part of the on-disk encoding.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
#[repr(u8)]
pub enum Exchange {
    Kraken = 1,
    Okx = 2,
    Coinbase = 3,
}

impl Exchange {
    pub const ALL: [Exchange; 3] = [Exchange::Kraken, Exchange::Okx, Exchange::Coinbase];

    pub const fn as_str(self) -> &'static str {
        match self {
            Exchange::Kraken => "kraken",
            Exchange::Okx => "okx",
            Exchange::Coinbase => "coinbase",
        }
    }

    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            1 => Some(Exchange::Kraken),
            2 => Some(Exchange::Okx),
            3 => Some(Exchange::Coinbase),
            _ => None,
        }
    }

    pub fn from_name(s: &str) -> Option<Self> {
        Self::ALL
            .into_iter()
            .find(|e| e.as_str().eq_ignore_ascii_case(s))
    }
}

impl fmt::Display for Exchange {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// Book side. The discriminant is part of the on-disk encoding.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(u8)]
pub enum Side {
    Bid = 0,
    Ask = 1,
}

impl Side {
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Side::Bid),
            1 => Some(Side::Ask),
            _ => None,
        }
    }
}

/// Maximum symbol length in bytes.
pub const SYMBOL_MAX: usize = 16;

/// Error building a [`Symbol`].
#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
#[error("invalid symbol {0:?}: must be 1-{SYMBOL_MAX} bytes of [A-Za-z0-9-/_]")]
pub struct SymbolError(pub String);

/// Venue-native instrument symbol ("BTC/USD", "BTC-USDT"), stored inline so
/// [`BookEvent`] stays `Copy` and allocation free.
#[derive(Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct Symbol {
    len: u8,
    bytes: [u8; SYMBOL_MAX],
}

impl Symbol {
    pub fn new(s: &str) -> Result<Self, SymbolError> {
        Self::from_bytes(s.as_bytes()).ok_or_else(|| SymbolError(s.to_owned()))
    }

    pub fn from_bytes(b: &[u8]) -> Option<Self> {
        let ok = !b.is_empty()
            && b.len() <= SYMBOL_MAX
            && b.iter()
                .all(|c| c.is_ascii_alphanumeric() || matches!(c, b'-' | b'/' | b'_'));
        if !ok {
            return None;
        }
        let mut bytes = [0u8; SYMBOL_MAX];
        bytes[..b.len()].copy_from_slice(b);
        Some(Self {
            len: b.len() as u8,
            bytes,
        })
    }

    pub fn as_bytes(&self) -> &[u8] {
        &self.bytes[..usize::from(self.len)]
    }

    pub fn as_str(&self) -> &str {
        // Construction guarantees ASCII.
        std::str::from_utf8(self.as_bytes()).unwrap_or_default()
    }

    /// Filesystem- and label-safe form: "BTC/USD" -> "BTC-USD".
    pub fn file_safe(&self) -> String {
        self.as_str().replace('/', "-")
    }
}

impl fmt::Debug for Symbol {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "Symbol({:?})", self.as_str())
    }
}

impl fmt::Display for Symbol {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// Integrity information the venue attached to the message this event came from.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Seq {
    /// Nothing to check.
    None,
    /// Kraken: CRC32 of the top 10 levels after applying the whole message.
    Checksum(u32),
    /// Coinbase: per-connection message counter, must increase by exactly 1.
    Single(u64),
    /// OKX: `prevSeqId` must equal the previous message's `seqId`.
    Linked { prev: i64, cur: i64 },
}

/// Bit flags on a [`BookEvent`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
pub struct EventFlags(pub u8);

impl EventFlags {
    /// Event is a level of a full snapshot. The first snapshot event of a batch
    /// replaces the book.
    pub const SNAPSHOT: u8 = 1 << 0;
    /// Last event of one exchange message. Integrity checks apply after it.
    pub const BATCH_END: u8 = 1 << 1;
    /// First event of one exchange message.
    pub const BATCH_START: u8 = 1 << 2;
    pub const ALL: u8 = Self::SNAPSHOT | Self::BATCH_END | Self::BATCH_START;

    pub const fn contains(self, bit: u8) -> bool {
        self.0 & bit != 0
    }

    pub const fn with(self, bit: u8) -> Self {
        Self(self.0 | bit)
    }
}

/// One price-level change, normalized across venues.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct BookEvent {
    pub exchange: Exchange,
    pub symbol: Symbol,
    /// Venue timestamp, nanoseconds since the Unix epoch.
    pub exchange_ts_ns: i64,
    /// Local receive time of the websocket frame, nanoseconds since the Unix epoch.
    pub recv_ts_ns: i64,
    pub side: Side,
    pub price: Price,
    /// Absolute size now resting at `price`; zero removes the level.
    pub size: Size,
    pub flags: EventFlags,
    pub seq: Seq,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn symbol_validation() {
        assert_eq!(
            Symbol::new("BTC/USD").map(|s| s.file_safe()),
            Ok("BTC-USD".to_owned())
        );
        assert!(Symbol::new("").is_err());
        assert!(Symbol::new("BTC USD").is_err());
        assert!(Symbol::new("ABCDEFGHIJKLMNOPQ").is_err());
        assert!(Symbol::new("ABCDEFGHIJKLMNOP").is_ok());
    }

    #[test]
    fn exchange_codes_round_trip() {
        for e in Exchange::ALL {
            assert_eq!(Exchange::from_u8(e as u8), Some(e));
            assert_eq!(Exchange::from_name(e.as_str()), Some(e));
        }
        assert_eq!(Exchange::from_u8(0), None);
    }
}
