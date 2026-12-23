#!/usr/bin/env python3
"""Summarise a soak run's metrics.csv (timestamp,metric,labels,value) per feed.

usage: soak-report.py metrics.csv [rss_budget_bytes]
Counters are reported as last minus first; a counter that went down means the recorder
restarted, so the drop is added back (the sum of per-restart increases).
"""
import csv
import sys
from collections import defaultdict

COUNTERS = [
    ("tv_checksum_checks_total", "checks"),
    ("tv_checksum_failures_total", "failures"),
    ("tv_sequence_gaps_total", "gaps"),
    ("tv_resyncs_total", "resyncs"),
    ("tv_reconnects_total", "reconnects"),
    ("tv_parse_errors_total", "parse_err"),
    ("tv_storage_dropped_total", "dropped"),
]


def main() -> int:
    path = sys.argv[1]
    budget = float(sys.argv[2]) if len(sys.argv) > 2 else 1 << 30
    series = defaultdict(list)  # (metric, labels) -> [(ts, value)]
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            series[(row["metric"], row["labels"])].append((row["timestamp"], float(row["value"])))

    def total(points):
        inc, prev = 0.0, None
        for _, v in points:
            inc += v if prev is None else (v - prev if v >= prev else v)
            prev = v
        return inc - points[0][1] if points else 0.0

    feeds = sorted({lb for (m, lb) in series if m == "tv_feed_connected"})
    scrapes = max((len(p) for p in series.values()), default=0)
    first = min((p[0][0] for p in series.values() if p), default="-")
    last = max((p[-1][0] for p in series.values() if p), default="-")
    print(f"scrapes: {scrapes}  from {first} to {last}")
    cols = [c[1] for c in COUNTERS]
    print(f"{'feed':32} {'up%':>6} " + " ".join(f"{c:>10}" for c in cols))
    bad = 0
    for lb in feeds:
        up = [v for _, v in series[("tv_feed_connected", lb)]]
        row = [total(series.get((m, lb), [])) for m, _ in COUNTERS]
        bad += int(row[1]) + int(row[6])
        print(f"{lb:32} {100 * sum(up) / len(up):6.1f} " + " ".join(f"{v:10.0f}" for v in row))
    rss = [v for pts in (series.get(("tv_process_resident_memory_bytes", ""), []),) for _, v in pts]
    if rss:
        peak = max(rss)
        print(f"peak RSS: {peak / 2**20:.0f} MiB of {budget / 2**20:.0f} MiB budget "
              f"({'OK' if peak < budget else 'OVER'})")
    print(f"checksum failures + dropped items: {bad}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
