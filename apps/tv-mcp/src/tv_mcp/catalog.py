"""Feeds under a .tvc root and the book queries the MCP tools answer.

Everything here works on fixed-point integers (10**-8) and exact decimal strings; floats are
never used for prices, sizes or times.
"""

from __future__ import annotations

import datetime as dt
import re
import threading
from dataclasses import dataclass, field
from decimal import Decimal
from pathlib import Path

import pyarrow as pa
import pyarrow.compute as pc

import tickvault

MAX_DEPTH = 1000
MAX_SERIES_POINTS = 10_000


class QueryError(ValueError):
    """A request the data can't answer (unknown feed, time out of range, bad argument)."""


def symbol_key(symbol: str) -> str:
    """BTC/USD, BTC-USD, btc_usd and btcusd all name the same instrument."""
    return re.sub(r"[^A-Z0-9]", "", symbol.upper())


def iso(ns: int) -> str:
    """ISO-8601 UTC with nanoseconds: 2026-12-21T01:40:00.123456789Z."""
    sec, frac = divmod(ns, 10**9)
    base = dt.datetime.fromtimestamp(sec, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S")
    return f"{base}.{frac:09d}Z" if frac else f"{base}Z"


def parse_time(t: str | int) -> int:
    try:
        return tickvault.to_ns(t)
    except (TypeError, ValueError) as e:
        raise QueryError(f"bad timestamp {t!r}: use ISO-8601 (UTC) or integer ns since epoch") from e


def half(a: int, b: int) -> str:
    """(a + b) / 2 as exact decimal text."""
    s = a + b
    text = tickvault.format_fixed(s // 2)
    if s % 2 == 0:
        return text
    if "." not in text:
        text += "."
    return text + "0" * (tickvault.SCALE_DECIMALS - len(text.split(".")[1])) + "5"


def ratio(total: int, n: int) -> str:
    """total / n at the fixed-point scale with 12 decimals, truncated toward zero."""
    q = Decimal(total * 10_000 // n if total >= 0 else -((-total * 10_000) // n))
    return f"{q.scaleb(-(tickvault.SCALE_DECIMALS + 4)):.12f}"


@dataclass
class Top:
    best_bid: int | None
    best_ask: int | None
    bid_size: int | None = None
    ask_size: int | None = None

    def fields(self) -> dict:
        both = self.best_bid is not None and self.best_ask is not None
        f = tickvault.format_fixed
        return {
            "best_bid": None if self.best_bid is None else f(self.best_bid),
            "best_ask": None if self.best_ask is None else f(self.best_ask),
            "mid": half(self.best_bid, self.best_ask) if both else None,
            "spread": f(self.best_ask - self.best_bid) if both else None,
        }


def _sides(book: pa.Table) -> tuple[pa.Table, pa.Table]:
    side = book.column("side")
    return book.filter(pc.equal(side, 0)), book.filter(pc.equal(side, 1))


def top_of(book: pa.Table) -> Top:
    bids, asks = _sides(book)
    bp, bs = bids.column("price"), bids.column("size")
    ap, as_ = asks.column("price"), asks.column("size")
    return Top(
        best_bid=bp[0].as_py() if len(bp) else None,
        best_ask=ap[0].as_py() if len(ap) else None,
        bid_size=bs[0].as_py() if len(bs) else None,
        ask_size=as_[0].as_py() if len(as_) else None,
    )


@dataclass
class Feed:
    exchange: str
    symbol: str
    files: list[tickvault.File] = field(default_factory=list)

    @property
    def first_ts(self) -> int:
        return min(f.first_ts for f in self.files if f.first_ts is not None)

    @property
    def last_ts(self) -> int:
        return max(f.last_ts for f in self.files if f.last_ts is not None)

    @property
    def events(self) -> int:
        return sum(f.events for f in self.files)

    def file_at(self, t: int) -> tickvault.File:
        """The file holding the book at t: the last one starting at or before t.

        Each file's book starts empty, so near the start of an hour file a book that the
        recorder carried across the rotation is only complete once a snapshot arrives.
        """
        if t < self.first_ts or t > self.last_ts:
            raise QueryError(
                f"{self.exchange} {self.symbol}: {iso(t)} is outside the recording "
                f"({iso(self.first_ts)} to {iso(self.last_ts)})"
            )
        chosen = self.files[0]
        for f in self.files:
            if f.first_ts is not None and f.first_ts <= t:
                chosen = f
        return chosen


class Catalog:
    """Every .tvc file under a root, grouped into feeds by (exchange, symbol)."""

    def __init__(self, root: str | Path) -> None:
        self.root = Path(root)
        if not self.root.is_dir():
            raise QueryError(f"data directory {self.root} does not exist")
        self._lock = threading.Lock()
        feeds: dict[tuple[str, str], Feed] = {}
        for path in sorted(self.root.rglob("*.tvc")):
            f = tickvault.open(str(path))
            if f.events == 0:
                continue
            key = (f.exchange, symbol_key(f.symbol))
            feeds.setdefault(key, Feed(f.exchange, f.symbol)).files.append(f)
        for feed in feeds.values():
            feed.files.sort(key=lambda f: f.first_ts)
        self.feeds = feeds

    def feed(self, exchange: str, symbol: str) -> Feed:
        key = (exchange.strip().lower(), symbol_key(symbol))
        if key not in self.feeds:
            known = ", ".join(f"{f.exchange} {f.symbol}" for f in self.feeds.values())
            raise QueryError(f"no feed {exchange} {symbol}; recorded feeds: {known}")
        return self.feeds[key]

    def book(self, exchange: str, symbol: str, t: int, depth: int) -> tuple[Feed, pa.Table]:
        if not 0 <= depth <= MAX_DEPTH:
            raise QueryError(f"depth must be 0..{MAX_DEPTH} (0: every level)")
        feed = self.feed(exchange, symbol)
        return feed, feed.file_at(t).book_at(t, depth)

    def get_book(self, exchange: str, symbol: str, ts: str | int, depth: int) -> dict:
        t = parse_time(ts)
        feed, book = self.book(exchange, symbol, t, depth)
        bids, asks = _sides(book)
        f = tickvault.format_fixed

        def levels(side: pa.Table) -> list[dict]:
            return [
                {"price": f(p), "size": f(s)}
                for p, s in zip(side.column("price").to_pylist(), side.column("size").to_pylist())
            ]

        return {
            "exchange": feed.exchange, "symbol": feed.symbol, "ts": iso(t), "ts_ns": t,
            **top_of(book).fields(), "bids": levels(bids), "asks": levels(asks),
        }

    def get_mid(self, exchange: str, symbol: str, ts: str | int) -> dict:
        t = parse_time(ts)
        feed, book = self.book(exchange, symbol, t, 1)
        top = top_of(book)
        f = tickvault.format_fixed
        return {
            "exchange": feed.exchange, "symbol": feed.symbol, "ts": iso(t), "ts_ns": t,
            **top.fields(),
            "best_bid_size": None if top.bid_size is None else f(top.bid_size),
            "best_ask_size": None if top.ask_size is None else f(top.ask_size),
        }

    def get_spread_series(
        self, exchange: str, symbol: str, start: str | int, end: str | int, step_seconds: str
    ) -> dict:
        t0, t1 = parse_time(start), parse_time(end)
        try:
            step = int(Decimal(str(step_seconds)) * 10**9)
        except ArithmeticError as e:
            raise QueryError(f"bad step_seconds {step_seconds!r}") from e
        if step <= 0 or t1 < t0:
            raise QueryError("need step_seconds > 0 and end >= start")
        if (t1 - t0) // step + 1 > MAX_SERIES_POINTS:
            raise QueryError(f"at most {MAX_SERIES_POINTS} points: use a larger step")
        feed = self.feed(exchange, symbol)
        feed.file_at(t0)
        feed.file_at(t1)
        points, spreads = [], []
        for t in range(t0, t1 + 1, step):
            top = top_of(feed.file_at(t).book_at(t, 1))
            points.append({"ts": iso(t), "ts_ns": t, **top.fields()})
            if top.best_bid is not None and top.best_ask is not None:
                spreads.append((top.best_ask - top.best_bid, t))
        stats: dict = {"n": len(spreads)}
        if spreads:
            lo = min(spreads, key=lambda x: x[0])  # first sample with the minimum
            hi = max(spreads, key=lambda x: x[0])
            f = tickvault.format_fixed
            stats |= {
                "mean_spread": ratio(sum(s for s, _ in spreads), len(spreads)),
                "min_spread": f(lo[0]), "min_spread_at": iso(lo[1]),
                "max_spread": f(hi[0]), "max_spread_at": iso(hi[1]),
            }
        return {
            "exchange": feed.exchange, "symbol": feed.symbol, "start": iso(t0), "end": iso(t1),
            "step_ns": step, "stats": stats, "points": points,
        }

    def get_volume(
        self, exchange: str, symbol: str, ts: str | int, levels: int | None,
        within_bps: int | None,
    ) -> dict:
        if (levels is None) == (within_bps is None):
            raise QueryError("give exactly one of levels or within_bps")
        if levels is not None and not 1 <= levels <= MAX_DEPTH:
            raise QueryError(f"levels must be 1..{MAX_DEPTH}")
        if within_bps is not None and not 0 <= within_bps < 10_000:
            raise QueryError("within_bps must be 0..9999")
        t = parse_time(ts)
        feed, book = self.book(exchange, symbol, t, levels or 0)
        top = top_of(book)
        bids, asks = _sides(book)
        if within_bps is not None:
            if top.best_bid is None or top.best_ask is None:
                raise QueryError("one side of the book is empty, so there is no mid")
            mid_x2 = top.best_bid + top.best_ask
            # Within the band, inclusive: 2e4 * price vs (bid + ask) * (1e4 -/+ bps). The
            # bounds are divided out in Python ints: multiplying the price column instead
            # overflows int64 on far-off quotes (Coinbase rests asks in the millions).
            lo = -(-(mid_x2 * (10_000 - within_bps)) // 20_000)  # ceil
            hi = (mid_x2 * (10_000 + within_bps)) // 20_000  # floor
            bids = bids.filter(pc.greater_equal(bids.column("price"), lo))
            asks = asks.filter(pc.less_equal(asks.column("price"), hi))
        bv = sum(bids.column("size").to_pylist())
        av = sum(asks.column("size").to_pylist())
        f = tickvault.format_fixed
        return {
            "exchange": feed.exchange, "symbol": feed.symbol, "ts": iso(t), "ts_ns": t,
            "levels": levels, "within_bps": within_bps, **top.fields(),
            "bid_volume": f(bv), "ask_volume": f(av), "total_volume": f(bv + av),
            "bid_levels_counted": bids.num_rows, "ask_levels_counted": asks.num_rows,
        }

    def list_feeds(self) -> dict:
        return {
            "feeds": [
                {
                    "exchange": feed.exchange, "symbol": feed.symbol,
                    "first_ts": iso(feed.first_ts), "last_ts": iso(feed.last_ts),
                    "first_ts_ns": feed.first_ts, "last_ts_ns": feed.last_ts,
                    "events": feed.events, "files": len(feed.files),
                }
                for feed in sorted(self.feeds.values(), key=lambda x: (x.exchange, x.symbol))
            ]
        }
