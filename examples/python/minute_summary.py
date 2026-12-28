#!/usr/bin/env python3
"""Per-minute update counts and the best bid/ask spread of a .tvc file.

    minute_summary.py FILE.tvc

The counts come from one scan() and a pyarrow group_by; the spread is book_at(depth=1) at the
start of each minute. Nothing here touches floats until the final print.
"""
import sys

import pyarrow as pa
import pyarrow.compute as pc

import tickvault

MINUTE = 60 * 10**9


def summarize(f):
    events = f.scan(f.first_ts, f.last_ts + 1)
    minute = pc.floor_temporal(events["recv_ts"], unit="minute")
    counts = pa.table({"minute": minute}).group_by("minute").aggregate([([], "count_all")])
    counts = counts.sort_by("minute")
    rows = []
    for m, n in zip(counts["minute"].to_pylist(), counts["count_all"].to_pylist()):
        t = max(int(m.timestamp()) * 10**9, f.first_ts)
        book = f.book_at(t, depth=1).to_pylist()
        bid = next((r["price"] for r in book if r["side"] == 0), None)
        ask = next((r["price"] for r in book if r["side"] == 1), None)
        spread = None if bid is None or ask is None else ask - bid
        rows.append((m, n, spread))
    return rows


def main(argv):
    f = tickvault.open(argv[1])
    print(f"{f.exchange} {f.symbol}: minute (UTC), updates, spread at the start of the minute")
    for m, n, spread in summarize(f):
        s = "n/a" if spread is None else tickvault.format_fixed(spread)
        print(f"{m:%H:%M}  {n:>8}  {s:>12}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv)
