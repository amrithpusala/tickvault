"""tv-mcp: an MCP server (stdio) over recorded TickVault order books.

    tv-mcp --data DIR        (or TV_MCP_DATA=DIR)

DIR holds .tvc files (tv-col convert's layout: <exchange>/<symbol>/<date>/<HH>.tvc).
"""

from __future__ import annotations

import argparse
import os
import sys
from typing import Annotated

import contextlib

import tickvault
from mcp.server import MCPServer
from mcp.server.mcpserver.exceptions import ToolError
from pydantic import BaseModel, Field

from .catalog import MAX_DEPTH, MAX_SERIES_POINTS, Catalog, QueryError

INSTRUCTIONS = """\
Recorded level-2 order books from crypto exchanges (TickVault). Use list_feeds_and_time_ranges
first to see which exchange/symbol pairs exist and the time range each covers.

Semantics:
- The book at time T is the exchange's book after every update received at or before T.
- Timestamps: ISO-8601 in UTC (e.g. 2026-12-21T01:40:00Z, fractional seconds allowed) or
  integer nanoseconds since the Unix epoch. Results give both.
- Prices and sizes are exact decimal strings in the venue's units (size in base currency).
- mid = (best_bid + best_ask) / 2, spread = best_ask - best_bid, both exact.
- Symbols are matched loosely: BTC/USD, BTC-USD and btcusd are the same.
"""

Price = Annotated[str, Field(description="Exact decimal")]
Time = Annotated[str, Field(description="ISO-8601 UTC with up to ns precision")]


class Level(BaseModel):
    price: Price
    size: Price


class Book(BaseModel):
    exchange: str
    symbol: str
    ts: Time
    ts_ns: int
    best_bid: Price | None
    best_ask: Price | None
    mid: Price | None
    spread: Price | None
    bids: list[Level] = Field(description="Best (highest) first")
    asks: list[Level] = Field(description="Best (lowest) first")


class Mid(BaseModel):
    exchange: str
    symbol: str
    ts: Time
    ts_ns: int
    best_bid: Price | None
    best_ask: Price | None
    mid: Price | None
    spread: Price | None
    best_bid_size: Price | None
    best_ask_size: Price | None


class SpreadPoint(BaseModel):
    ts: Time
    ts_ns: int
    best_bid: Price | None
    best_ask: Price | None
    mid: Price | None
    spread: Price | None


class SpreadStats(BaseModel):
    n: int = Field(description="Samples with both sides present")
    mean_spread: str | None = Field(None, description="Exact mean, 12 decimals, truncated")
    min_spread: Price | None = None
    min_spread_at: Time | None = Field(None, description="First sample with the minimum")
    max_spread: Price | None = None
    max_spread_at: Time | None = Field(None, description="First sample with the maximum")


class SpreadSeries(BaseModel):
    exchange: str
    symbol: str
    start: Time
    end: Time
    step_ns: int
    stats: SpreadStats
    points: list[SpreadPoint]


class Volume(BaseModel):
    exchange: str
    symbol: str
    ts: Time
    ts_ns: int
    levels: int | None
    within_bps: int | None
    best_bid: Price | None
    best_ask: Price | None
    mid: Price | None
    spread: Price | None
    bid_volume: Price = Field(description="Sum of bid sizes counted")
    ask_volume: Price = Field(description="Sum of ask sizes counted")
    total_volume: Price
    bid_levels_counted: int
    ask_levels_counted: int


class FeedInfo(BaseModel):
    exchange: str
    symbol: str
    first_ts: Time
    last_ts: Time
    first_ts_ns: int
    last_ts_ns: int
    events: int
    files: int


class Feeds(BaseModel):
    feeds: list[FeedInfo]


@contextlib.contextmanager
def answering():
    """Errors the caller can act on (unknown feed, time out of range, bad file) reach the
    model with their message; anything else is a crash and stays in the server log."""
    try:
        yield
    except (QueryError, tickvault.TickVaultError) as e:
        raise ToolError(str(e)) from e


def build_server(catalog: Catalog) -> MCPServer:
    mcp = MCPServer("tickvault", instructions=INSTRUCTIONS, version="0.1.0")

    @mcp.tool()
    def list_feeds_and_time_ranges() -> Feeds:
        """Every recorded feed (exchange, symbol) with its first and last event time."""
        with answering():
            return Feeds.model_validate(catalog.list_feeds())

    @mcp.tool()
    def get_book(
        exchange: Annotated[str, Field(description="kraken, okx or coinbase")],
        symbol: Annotated[str, Field(description="e.g. BTC/USD, BTC-USDT")],
        ts: Annotated[str, Field(description="ISO-8601 UTC or integer ns")],
        depth: Annotated[int, Field(ge=0, le=MAX_DEPTH, description="Levels per side, 0: all")] = 10,
    ) -> Book:
        """The order book at a time: the best `depth` levels per side, plus mid and spread."""
        with answering():
            return Book.model_validate(catalog.get_book(exchange, symbol, ts, depth))

    @mcp.tool()
    def get_mid_price(
        exchange: Annotated[str, Field(description="kraken, okx or coinbase")],
        symbol: Annotated[str, Field(description="e.g. BTC/USD, BTC-USDT")],
        ts: Annotated[str, Field(description="ISO-8601 UTC or integer ns")],
    ) -> Mid:
        """Best bid, best ask (with sizes), mid price and spread at a time."""
        with answering():
            return Mid.model_validate(catalog.get_mid(exchange, symbol, ts))

    @mcp.tool()
    def get_spread_series(
        exchange: Annotated[str, Field(description="kraken, okx or coinbase")],
        symbol: Annotated[str, Field(description="e.g. BTC/USD, BTC-USDT")],
        start: Annotated[str, Field(description="ISO-8601 UTC or integer ns")],
        end: Annotated[str, Field(description="ISO-8601 UTC or integer ns, inclusive")],
        step_seconds: Annotated[
            str, Field(description="Sampling interval in seconds as a decimal string, e.g. '60'")
        ] = "60",
    ) -> SpreadSeries:
        """Top of book sampled at start, start + step, ... up to end, with spread statistics
        (mean, min, max over the samples). At most 10,000 points."""
        with answering():
            return SpreadSeries.model_validate(
                catalog.get_spread_series(exchange, symbol, start, end, step_seconds)
            )

    @mcp.tool()
    def get_volume_at_levels(
        exchange: Annotated[str, Field(description="kraken, okx or coinbase")],
        symbol: Annotated[str, Field(description="e.g. BTC/USD, BTC-USDT")],
        ts: Annotated[str, Field(description="ISO-8601 UTC or integer ns")],
        levels: Annotated[
            int | None, Field(ge=1, le=MAX_DEPTH, description="Sum the best N levels per side")
        ] = None,
        within_bps: Annotated[
            int | None,
            Field(ge=0, le=9999, description="Or: sum levels priced within B basis points of "
                  "the mid, inclusive"),
        ] = None,
    ) -> Volume:
        """Resting size per side at a time, over the best N levels or within B bps of the mid.
        Give exactly one of levels or within_bps."""
        with answering():
            return Volume.model_validate(catalog.get_volume(exchange, symbol, ts, levels, within_bps))

    return mcp


def main(argv: list[str] | None = None) -> None:
    ap = argparse.ArgumentParser(prog="tv-mcp", description=__doc__.split("\n")[0])
    ap.add_argument("--data", default=os.environ.get("TV_MCP_DATA"), help="directory of .tvc files")
    args = ap.parse_args(argv)
    if not args.data:
        ap.error("--data (or TV_MCP_DATA) is required")
    try:
        catalog = Catalog(args.data)
    except QueryError as e:
        print(f"tv-mcp: {e}", file=sys.stderr)
        sys.exit(2)
    build_server(catalog).run()


__all__ = ["MAX_SERIES_POINTS", "build_server", "main"]
