"""Read TickVault .tvc order book files as Arrow tables.

    import tickvault
    f = tickvault.open("kraken/BTC-USD/2026-12-21/01.tvc")
    book = f.book_at("2026-12-21T01:40:00Z", depth=10)   # pyarrow.Table
    events = f.scan(f.first_ts, f.first_ts + 60 * 10**9)  # pyarrow.Table

Times are nanoseconds since the Unix epoch (int), datetime objects, or ISO-8601 strings
(UTC if no offset is given). Prices and sizes are int64 fixed-point at 10**-8
(``SCALE_DECIMALS``); use ``to_decimal`` for exact values. Floats are never involved.

The book at t is the book after every event whose time key (running max of recv_ts) is <= t.
``scan(t0, t1)`` returns the events whose time key is in [t0, t1], one record batch per row
group. Its int64 columns are the decoder's buffers, not copies. side and flags are unpacked
from a packed byte per row.
"""

from __future__ import annotations

import datetime as _dt
from decimal import Decimal
from typing import Iterable

import pyarrow as pa

from ._native import SCALE_DECIMALS, TickVaultError, write_tvc
from ._native import File as _NativeFile

__all__ = [
    "File",
    "format_fixed",
    "SCALE_DECIMALS",
    "SCAN_COLUMNS",
    "TickVaultError",
    "open",
    "to_decimal",
    "to_ns",
    "write_tvc",
]

SCAN_COLUMNS = ("recv_ts", "exchange_ts", "side", "price", "size", "flags")
_I64_MIN = -(2**63)
_I64_MAX = 2**63 - 1


def to_decimal(raw: int) -> Decimal:
    """Exact decimal value of a fixed-point price or size."""
    return Decimal(format_fixed(raw))


def format_fixed(raw: int) -> str:
    """Plain decimal text of a fixed-point value, trailing zeros trimmed: 4528520000000 ->
    "45285.2". The same text as tv-col prints."""
    raw = int(raw)
    sign = "-" if raw < 0 else ""
    whole, frac = divmod(abs(raw), 10**SCALE_DECIMALS)
    if frac == 0:
        return f"{sign}{whole}"
    return f"{sign}{whole}." + str(frac).rjust(SCALE_DECIMALS, "0").rstrip("0")


def to_ns(t: int | str | _dt.datetime) -> int:
    """Nanoseconds since the Unix epoch from an int, a datetime or an ISO-8601 string."""
    if isinstance(t, bool):
        raise TypeError("time must be int ns, datetime or ISO-8601 string")
    if isinstance(t, int):
        return t
    if isinstance(t, str):
        s = t.strip()
        if s.lstrip("-").isdigit():
            return int(s)
        return _iso_to_ns(s)
    if isinstance(t, _dt.datetime):
        if t.tzinfo is None:
            t = t.replace(tzinfo=_dt.timezone.utc)
        delta = t - _dt.datetime(1970, 1, 1, tzinfo=_dt.timezone.utc)
        return (delta.days * 86_400 + delta.seconds) * 10**9 + delta.microseconds * 1_000
    raise TypeError("time must be int ns, datetime or ISO-8601 string")


def _iso_to_ns(s: str) -> int:
    # datetime keeps microseconds; parse up to 9 fractional digits by hand.
    if s.endswith(("Z", "z")):
        s = s[:-1] + "+00:00"
    frac_ns = 0
    dot = s.find(".")
    if dot != -1:
        end = dot + 1
        while end < len(s) and s[end].isdigit():
            end += 1
        digits = s[dot + 1 : end]
        if not digits or len(digits) > 9:
            raise ValueError(f"bad fractional seconds in {s!r}")
        frac_ns = int(digits.ljust(9, "0"))
        s = s[:dot] + s[end:]
    d = _dt.datetime.fromisoformat(s)
    if d.tzinfo is None:
        d = d.replace(tzinfo=_dt.timezone.utc)
    return to_ns(d) + frac_ns


class File:
    """One .tvc file (one feed, one hour)."""

    def __init__(self, path: str) -> None:
        self._f = _NativeFile(str(path))

    path = property(lambda self: self._f.path)
    exchange = property(lambda self: self._f.exchange)
    symbol = property(lambda self: self._f.symbol)
    events = property(lambda self: self._f.events)
    groups = property(lambda self: self._f.groups)
    file_size = property(lambda self: self._f.file_size)
    first_ts = property(lambda self: self._f.first_ts, doc="Smallest recv_ts (ns), or None")
    last_ts = property(lambda self: self._f.last_ts, doc="Largest recv_ts (ns), or None")
    closed = property(lambda self: self._f.closed)

    def book_at(self, t: int | str | _dt.datetime, depth: int = 0) -> pa.Table:
        """The book at t: columns side (0 bid, 1 ask), level (0 = best), price, size.

        Bids come first, best to worst, then asks. depth 0 returns every level.
        """
        if depth < 0:
            raise ValueError("depth must be >= 0")
        return pa.table(pa.record_batch(self._f.book_at(to_ns(t), depth)))

    def scan(
        self,
        t0: int | str | _dt.datetime | None = None,
        t1: int | str | _dt.datetime | None = None,
        columns: Iterable[str] = SCAN_COLUMNS,
        threads: int = 0,
    ) -> pa.Table:
        """Events with time key in [t0, t1] (None: unbounded), one batch per row group."""
        cols = list(columns)
        lo = _I64_MIN if t0 is None else to_ns(t0)
        hi = _I64_MAX if t1 is None else to_ns(t1)
        batches = [pa.record_batch(b) for b in self._f.scan(lo, hi, cols, threads)]
        if not batches:
            batches = [pa.record_batch(self._f.empty_scan(cols))]
        return pa.Table.from_batches(batches)

    def scan_batches(self, t0=None, t1=None, columns=SCAN_COLUMNS, threads=0):
        """The native batches of scan(), for zero-copy checks (buffer_address)."""
        lo = _I64_MIN if t0 is None else to_ns(t0)
        hi = _I64_MAX if t1 is None else to_ns(t1)
        return self._f.scan(lo, hi, list(columns), threads)

    def close(self) -> None:
        """Release the file. Tables already returned stay valid."""
        self._f.close()

    def __enter__(self) -> File:
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def __repr__(self) -> str:
        return f"tickvault.File({self.path!r}, {self.exchange} {self.symbol}, events={self.events})"


def open(path: str) -> File:  # noqa: A001 - mirrors builtins.open on purpose
    """Open a .tvc file."""
    return File(path)
