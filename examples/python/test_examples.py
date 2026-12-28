"""Run the examples against a converted file. Set TVC to a .tvc file (skipped otherwise):

    TVC=runs/<run>/tvc/kraken/BTC-USD/2026-12-21/01.tvc make examples-test
"""
import os
import subprocess
import sys
from pathlib import Path

import pytest
import tickvault

TVC = os.environ.get("TVC")
pytestmark = pytest.mark.skipif(not TVC or not Path(TVC).is_file(), reason="set TVC to a .tvc file")
HERE = Path(__file__).parent


def run(script, *args):
    r = subprocess.run([sys.executable, str(HERE / script), TVC, *args],
                       capture_output=True, text=True, check=True)
    return r.stdout


def test_book_snapshot_matches_book_at():
    f = tickvault.open(TVC)
    out = run("book_snapshot.py", "1", "3")
    book = f.book_at(f.first_ts + 10**9, depth=3).to_pylist()
    best_bid = next(r["price"] for r in book if r["side"] == 0 and r["level"] == 0)
    best_ask = next(r["price"] for r in book if r["side"] == 1 and r["level"] == 0)
    assert f"spread {tickvault.format_fixed(best_ask - best_bid)}" in out
    assert out.count(" bid ") == 3 and out.count(" ask ") == 3


def test_minute_summary_counts_every_event():
    f = tickvault.open(TVC)
    out = run("minute_summary.py")
    total = sum(int(line.split()[1]) for line in out.splitlines()[1:])
    assert total == f.scan(f.first_ts, f.last_ts + 1).num_rows
