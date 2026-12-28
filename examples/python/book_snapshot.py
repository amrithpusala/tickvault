#!/usr/bin/env python3
"""Reconstruct the order book at one moment of a .tvc file and print it.

    book_snapshot.py FILE.tvc [SECONDS_IN] [DEPTH]

SECONDS_IN is the offset from the file's first event (default: halfway). Prices and sizes are
int64 at 1e-8, so they are formatted with tickvault.format_fixed instead of going through float.
"""
import sys

import tickvault


def top_of_book(table):
    """(best bid, best ask) as (price, size) int pairs, from a book_at table (level 0 = best)."""
    rows = table.to_pylist()
    bid = next(r for r in rows if r["side"] == 0 and r["level"] == 0)
    ask = next(r for r in rows if r["side"] == 1 and r["level"] == 0)
    return (bid["price"], bid["size"]), (ask["price"], ask["size"])


def main(argv):
    path = argv[1]
    f = tickvault.open(path)
    offset = int(float(argv[2]) * 1e9) if len(argv) > 2 else (f.last_ts - f.first_ts) // 2
    depth = int(argv[3]) if len(argv) > 3 else 5
    t = f.first_ts + offset
    book = f.book_at(t, depth=depth)
    print(f"{f.exchange} {f.symbol} at first_ts + {offset / 1e9:.3f} s, depth {depth}")
    for side, name in ((1, "ask"), (0, "bid")):
        rows = [r for r in book.to_pylist() if r["side"] == side]
        for r in sorted(rows, key=lambda r: r["level"], reverse=side == 1):
            print(f"  {name} {r['level']}  {tickvault.format_fixed(r['price']):>14}  "
                  f"{tickvault.format_fixed(r['size']):>16}")
    (bp, _), (ap, _) = top_of_book(book)
    print(f"spread {tickvault.format_fixed(ap - bp)}  mid {tickvault.format_fixed((ap + bp) // 2)}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv)
