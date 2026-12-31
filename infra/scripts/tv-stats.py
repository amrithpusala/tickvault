#!/usr/bin/env python3
"""Recording stats from the VM's Prometheus, read over ssh (read-only: only GET queries).

    TV_SYNC_HOST=ubuntu@<vm-ip> infra/scripts/tv-stats.py [--window 30d] [--json]
    TV_SYNC_HOST=ubuntu@<vm-ip> infra/scripts/tv-stats.py --daily [--from 2026-12-23] [--csv out.csv]

Prometheus on the VM keeps the history, so the numbers survive recorder restarts (the recorder's
own counters reset to zero). Totals use increase() over the window, which extrapolates a little
at the window's ends, so read them as approximate. Uptime is the mean of tv_feed_connected over
the six feeds. Kraken is the only feed with an exchange checksum.

--daily prints one row per feed per complete UTC day (up to yesterday): scrape samples that day,
feed uptime % (mean of tv_feed_connected over the samples that exist, so a day when Prometheus
itself was down shows fewer samples and is not counted as downtime), updates, reconnects,
sequence gaps, resyncs, dropped items and Kraken checksum checks/failures. A day with far fewer
samples than the others is partial (the first day, or a Prometheus outage). The VM's Prometheus
keeps 15 days by default, so export this before the early days age out.
"""
import argparse
import csv
import datetime
import json
import os
import shlex
import subprocess
import sys
import urllib.parse

QUERIES = {
    "updates": "sum(increase(tv_book_events_total[{w}]))",
    "uptime_pct": "100 * avg(avg_over_time(tv_feed_connected[{w}]))",
    "checksum_checks": 'sum(increase(tv_checksum_checks_total{{exchange="kraken"}}[{w}]))',
    "checksum_failures": 'sum(increase(tv_checksum_failures_total{{exchange="kraken"}}[{w}]))',
    "gaps": "sum(increase(tv_sequence_gaps_total[{w}]))",
    "dropped": "sum(increase(tv_storage_dropped_total[{w}]))",
}


def _result(host: str, expr: str, at: int | None) -> list:
    params = {"query": expr}
    if at is not None:
        params["time"] = str(at)
    url = "http://127.0.0.1:9090/api/v1/query?" + urllib.parse.urlencode(params)
    remote = "curl -sf " + shlex.quote(url)
    out = subprocess.run(
        ["ssh", "-o", "BatchMode=yes", host, remote],
        check=True, capture_output=True, text=True, timeout=60,
    ).stdout
    body = json.loads(out)
    if body.get("status") != "success":
        raise RuntimeError(f"prometheus error for {expr}: {out[:200]}")
    return body["data"]["result"]


def query(host: str, expr: str) -> float:
    result = _result(host, expr, None)
    return float(result[0]["value"][1]) if result else 0.0


DAILY = {
    "samples": "count_over_time(tv_feed_connected[1d])",
    "uptime_pct": "100 * avg_over_time(tv_feed_connected[1d])",
    "updates": "increase(tv_book_events_total[1d])",
    "reconnects": "increase(tv_reconnects_total[1d])",
    "gaps": "increase(tv_sequence_gaps_total[1d])",
    "resyncs": "increase(tv_resyncs_total[1d])",
    "dropped": "increase(tv_storage_dropped_total[1d])",
    "checksum_checks": "increase(tv_checksum_checks_total[1d])",
    "checksum_failures": "increase(tv_checksum_failures_total[1d])",
}
FIELDS = ["day", "exchange", "symbol", *DAILY]


def daily(host: str, first: datetime.date, last: datetime.date) -> list[dict]:
    """One row per feed per UTC day first..last (inclusive); each evaluated at the day's end."""
    rows = []
    day = first
    while day <= last:
        end = int(datetime.datetime.combine(
            day + datetime.timedelta(days=1), datetime.time(), datetime.timezone.utc).timestamp())
        feeds: dict[tuple[str, str], dict] = {}
        for name, expr in DAILY.items():
            for r in _result(host, expr, end):
                key = (r["metric"]["exchange"], r["metric"]["symbol"])
                feeds.setdefault(key, {})[name] = float(r["value"][1])
        for (ex, sym), vals in sorted(feeds.items()):
            row = {"day": day.isoformat(), "exchange": ex, "symbol": sym}
            for name in DAILY:
                v = vals.get(name, 0.0)
                row[name] = f"{v:.3f}" if name == "uptime_pct" else str(round(v))
            rows.append(row)
        day += datetime.timedelta(days=1)
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--window", default="30d", help="Prometheus range, e.g. 7d (default 30d)")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--daily", action="store_true", help="one row per feed per complete UTC day")
    ap.add_argument("--from", dest="first", default="2026-12-23", help="first day for --daily")
    ap.add_argument("--csv", help="with --daily, write CSV to this file instead of a table")
    ap.add_argument("--host", default=os.environ.get("TV_SYNC_HOST"))
    args = ap.parse_args()
    if not args.host:
        print("set TV_SYNC_HOST=ubuntu@<vm-ip> or pass --host", file=sys.stderr)
        return 2
    if args.daily:
        today = datetime.datetime.now(datetime.timezone.utc).date()
        try:
            rows = daily(args.host, datetime.date.fromisoformat(args.first),
                         today - datetime.timedelta(days=1))
        except (subprocess.SubprocessError, RuntimeError, ValueError, KeyError) as e:
            print(f"tv-stats: {e}", file=sys.stderr)
            return 1
        out = open(args.csv, "w", newline="") if args.csv else sys.stdout
        w = csv.DictWriter(out, fieldnames=FIELDS, lineterminator="\n")
        w.writeheader()
        w.writerows(rows)
        if args.csv:
            out.close()
        return 0
    try:
        stats = {k: query(args.host, q.format(w=args.window)) for k, q in QUERIES.items()}
    except (subprocess.SubprocessError, RuntimeError, ValueError, KeyError) as e:
        print(f"tv-stats: {e}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps({"window": args.window, **stats}))
        return 0
    print(f"window                {args.window} (approximate, from increase())")
    print(f"book updates          {stats['updates']:,.0f}")
    print(f"feed uptime           {stats['uptime_pct']:.3f} %")
    print(f"kraken checksums      {stats['checksum_checks']:,.0f} checked, "
          f"{stats['checksum_failures']:,.0f} failed")
    print(f"sequence gaps         {stats['gaps']:,.0f}")
    print(f"dropped items         {stats['dropped']:,.0f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
