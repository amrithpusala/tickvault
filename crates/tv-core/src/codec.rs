//! Binary encoding of [`BookEvent`] (record payload inside event segments).
//!
//! Layout v1, little endian:
//! ```text
//! u8 version | u8 exchange | u8 side | u8 flags | u8 symbol_len | symbol bytes
//! i64 exchange_ts_ns | i64 recv_ts_ns | i64 price | i64 size
//! u8 seq_tag | seq payload (0: none, 1: u32, 2: u64, 3: i64 prev + i64 cur)
//! ```

use crate::event::{BookEvent, EventFlags, Exchange, Seq, Side, Symbol};
use crate::fixed::{Price, Size};

pub const CODEC_VERSION: u8 = 1;
/// Largest possible encoded event.
pub const MAX_ENCODED_LEN: usize = 5 + crate::event::SYMBOL_MAX + 32 + 1 + 16;

#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum DecodeError {
    #[error("record truncated")]
    Truncated,
    #[error("unsupported codec version {0}")]
    Version(u8),
    #[error("unknown exchange code {0}")]
    Exchange(u8),
    #[error("unknown side code {0}")]
    Side(u8),
    #[error("unknown flag bits {0:#x}")]
    Flags(u8),
    #[error("invalid symbol bytes")]
    Symbol,
    #[error("unknown seq tag {0}")]
    SeqTag(u8),
    #[error("{0} trailing bytes after record")]
    Trailing(usize),
}

impl BookEvent {
    /// Append the encoded event to `buf`.
    pub fn encode(&self, buf: &mut Vec<u8>) {
        buf.reserve(MAX_ENCODED_LEN);
        buf.push(CODEC_VERSION);
        buf.push(self.exchange as u8);
        buf.push(self.side as u8);
        buf.push(self.flags.0);
        let sym = self.symbol.as_bytes();
        buf.push(sym.len() as u8);
        buf.extend_from_slice(sym);
        buf.extend_from_slice(&self.exchange_ts_ns.to_le_bytes());
        buf.extend_from_slice(&self.recv_ts_ns.to_le_bytes());
        buf.extend_from_slice(&self.price.0.to_le_bytes());
        buf.extend_from_slice(&self.size.0.to_le_bytes());
        match self.seq {
            Seq::None => buf.push(0),
            Seq::Checksum(c) => {
                buf.push(1);
                buf.extend_from_slice(&c.to_le_bytes());
            }
            Seq::Single(n) => {
                buf.push(2);
                buf.extend_from_slice(&n.to_le_bytes());
            }
            Seq::Linked { prev, cur } => {
                buf.push(3);
                buf.extend_from_slice(&prev.to_le_bytes());
                buf.extend_from_slice(&cur.to_le_bytes());
            }
        }
    }

    /// Decode exactly one event occupying all of `bytes`.
    pub fn decode(bytes: &[u8]) -> Result<Self, DecodeError> {
        let mut r = Reader(bytes);
        let version = r.u8()?;
        if version != CODEC_VERSION {
            return Err(DecodeError::Version(version));
        }
        let ex = r.u8()?;
        let exchange = Exchange::from_u8(ex).ok_or(DecodeError::Exchange(ex))?;
        let sd = r.u8()?;
        let side = Side::from_u8(sd).ok_or(DecodeError::Side(sd))?;
        let fl = r.u8()?;
        if fl & !EventFlags::ALL != 0 {
            return Err(DecodeError::Flags(fl));
        }
        let sym_len = usize::from(r.u8()?);
        let symbol = Symbol::from_bytes(r.take(sym_len)?).ok_or(DecodeError::Symbol)?;
        let exchange_ts_ns = r.i64()?;
        let recv_ts_ns = r.i64()?;
        let price = Price(r.i64()?);
        let size = Size(r.i64()?);
        let seq = match r.u8()? {
            0 => Seq::None,
            1 => Seq::Checksum(u32::from_le_bytes(r.array()?)),
            2 => Seq::Single(u64::from_le_bytes(r.array()?)),
            3 => Seq::Linked {
                prev: r.i64()?,
                cur: r.i64()?,
            },
            t => return Err(DecodeError::SeqTag(t)),
        };
        if !r.0.is_empty() {
            return Err(DecodeError::Trailing(r.0.len()));
        }
        Ok(BookEvent {
            exchange,
            symbol,
            exchange_ts_ns,
            recv_ts_ns,
            side,
            price,
            size,
            flags: EventFlags(fl),
            seq,
        })
    }
}

struct Reader<'a>(&'a [u8]);

impl<'a> Reader<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8], DecodeError> {
        if self.0.len() < n {
            return Err(DecodeError::Truncated);
        }
        let (head, tail) = self.0.split_at(n);
        self.0 = tail;
        Ok(head)
    }

    fn array<const N: usize>(&mut self) -> Result<[u8; N], DecodeError> {
        let mut out = [0u8; N];
        out.copy_from_slice(self.take(N)?);
        Ok(out)
    }

    fn u8(&mut self) -> Result<u8, DecodeError> {
        Ok(self.array::<1>()?[0])
    }

    fn i64(&mut self) -> Result<i64, DecodeError> {
        Ok(i64::from_le_bytes(self.array()?))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use proptest::prelude::*;

    fn arb_exchange() -> impl Strategy<Value = Exchange> {
        prop::sample::select(Exchange::ALL.to_vec())
    }

    fn arb_symbol() -> impl Strategy<Value = Symbol> {
        "[A-Za-z0-9/_-]{1,16}".prop_map(|s| Symbol::new(&s).expect("regex yields valid symbols"))
    }

    fn arb_seq() -> impl Strategy<Value = Seq> {
        prop_oneof![
            Just(Seq::None),
            any::<u32>().prop_map(Seq::Checksum),
            any::<u64>().prop_map(Seq::Single),
            (any::<i64>(), any::<i64>()).prop_map(|(prev, cur)| Seq::Linked { prev, cur }),
        ]
    }

    prop_compose! {
        fn arb_event()(
            exchange in arb_exchange(),
            symbol in arb_symbol(),
            exchange_ts_ns in any::<i64>(),
            recv_ts_ns in any::<i64>(),
            ask in any::<bool>(),
            price in any::<i64>(),
            size in any::<i64>(),
            flags in 0u8..=EventFlags::ALL,
            seq in arb_seq(),
        ) -> BookEvent {
            BookEvent {
                exchange,
                symbol,
                exchange_ts_ns,
                recv_ts_ns,
                side: if ask { Side::Ask } else { Side::Bid },
                price: Price(price),
                size: Size(size),
                flags: EventFlags(flags),
                seq,
            }
        }
    }

    proptest! {
        #[test]
        fn round_trip(ev in arb_event()) {
            let mut buf = Vec::new();
            ev.encode(&mut buf);
            prop_assert!(buf.len() <= MAX_ENCODED_LEN);
            prop_assert_eq!(BookEvent::decode(&buf), Ok(ev));
        }

        #[test]
        fn every_strict_prefix_fails(ev in arb_event()) {
            let mut buf = Vec::new();
            ev.encode(&mut buf);
            for n in 0..buf.len() {
                prop_assert!(BookEvent::decode(&buf[..n]).is_err());
            }
        }

        #[test]
        fn trailing_bytes_rejected(ev in arb_event(), extra in prop::collection::vec(any::<u8>(), 1..8)) {
            let mut buf = Vec::new();
            ev.encode(&mut buf);
            buf.extend_from_slice(&extra);
            prop_assert!(matches!(BookEvent::decode(&buf), Err(DecodeError::Trailing(_))));
        }

        #[test]
        fn decode_arbitrary_bytes_never_panics(bytes in prop::collection::vec(any::<u8>(), 0..96)) {
            let _ = BookEvent::decode(&bytes);
        }
    }
}
