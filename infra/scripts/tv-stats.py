#!/usr/bin/env python3
"""Recording stats from the VM's Prometheus, read over ssh (read-only: only GET queries).

    TV_SYNC_HOST=ubuntu@<vm-ip> infra/scripts/tv-stats.py [--window 30d] [--json]

Prometheus on the VM keeps the history, so the numbers survive recorder restarts (the recorder's
own counters reset to zero). Totals use increase() over the window, which extrapolates a little
at the window's ends, so read them as approximate. Uptime is the mean of tv_feed_connected over
the six feeds. Kraken is the only feed with an exchange checksum.
"""
import argparse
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


def query(host: str, expr: str) -> float:
    url = "http://127.0.0.1:9090/api/v1/query?" + urllib.parse.urlencode({"query": expr})
    remote = "curl -sf " + shlex.quote(url)
    out = subprocess.run(
        ["ssh", "-o", "BatchMode=yes", host, remote],
        check=True, capture_output=True, text=True, timeout=60,
    ).stdout
    body = json.loads(out)
    if body.get("status") != "success":
        raise RuntimeError(f"prometheus error for {expr}: {out[:200]}")
    result = body["data"]["result"]
    return float(result[0]["value"][1]) if result else 0.0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--window", default="30d", help="Prometheus range, e.g. 7d (default 30d)")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--host", default=os.environ.get("TV_SYNC_HOST"))
    args = ap.parse_args()
    if not args.host:
        print("set TV_SYNC_HOST=ubuntu@<vm-ip> or pass --host", file=sys.stderr)
        return 2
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
