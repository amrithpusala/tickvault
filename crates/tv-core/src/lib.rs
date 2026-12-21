//! Shared types for TickVault: fixed-point prices and sizes, and the normalized
//! [`BookEvent`] with its binary encoding.

pub mod event;
pub mod fixed;

pub use event::{BookEvent, EventFlags, Exchange, Seq, Side, Symbol, SymbolError};
pub use fixed::{FixedError, Price, SCALE, SCALE_DECIMALS, Size, parse_fixed};
