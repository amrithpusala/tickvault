import datetime as dt
import gc
import json
import os
import random
import shutil
import subprocess
from decimal import Decimal
from pathlib import Path

import pyarrow as pa
import pytest

import tickvault

SNAPSHOT, BATCH_END, BATCH_START = 1, 2, 4
BASE_TS = 1_797_816_400_000_000_000


def random_stream(rng: random.Random, batches: int):
    """Messages like a recorder writes: shared timestamps, start/end flags, snapshots, and a
    clock that sometimes steps back."""
    rows = []  # (recv_ts, side, price, size, flags)
    ts = BASE_TS
    mid = rng.randrange(1_000, 100_000) * 10**8
    for b in range(batches):
        ts += rng.randrange(-5_000_000, 0) if rng.random() < 0.05 else rng.randrange(0, 200_000_000)
        snapshot = b == 0 or rng.random() < 0.05
        n = rng.randrange(1, 40 if snapshot else 8)
        for i in range(n):
            side = rng.randrange(2)
            off = rng.randrange(1, 50) * 10**6
            price = mid - off if side == 0 else mid + off
            size = 0 if (not snapshot and rng.random() < 0.3) else rng.randrange(1, 10**9)
            fl = SNAPSHOT if snapshot else 0
            fl |= BATCH_START if i == 0 else 0
            fl |= BATCH_END if i == n - 1 else 0
            rows.append((ts, side, price, size, fl))
        mid += rng.randrange(-3, 4) * 10**6
    return rows


def write(path, rows, rows_per_group=16, keyframe_rows=64, exchange="kraken"):
    cols = list(zip(*rows)) if rows else [[], [], [], [], []]
    tickvault.write_tvc(
        str(path), exchange, "BTC/USD", list(cols[0]), list(cols[1]), list(cols[2]),
        list(cols[3]), list(cols[4]), rows_per_group, keyframe_rows,
    )
    return path


def replay(rows, t):
    """The book at t, the slow way: (bids, asks) as {price: size}."""
    bids, asks, key = {}, {}, None
    for ts, side, price, size, fl in rows:
        key = ts if key is None else max(key, ts)
        if key > t:
            break
        if fl & SNAPSHOT and fl & BATCH_START:
            bids.clear()
            asks.clear()
        book = bids if side == 0 else asks
        if size > 0:
            book[price] = size
        else:
            book.pop(price, None)
    return bids, asks


def as_levels(table):
    d = table.to_pydict()
    bids = [(p, s) for side, p, s in zip(d["side"], d["price"], d["size"]) if side == 0]
    asks = [(p, s) for side, p, s in zip(d["side"], d["price"], d["size"]) if side == 1]
    return bids, asks


@pytest.fixture
def stream(tmp_path):
    rows = random_stream(random.Random(7), 300)
    return write(tmp_path / "f.tvc", rows), rows


def test_metadata(stream):
    path, rows = stream
    f = tickvault.open(str(path))
    assert (f.exchange, f.symbol, f.events) == ("kraken", "BTC/USD", len(rows))
    assert f.first_ts == min(r[0] for r in rows)
    assert f.last_ts == max(r[0] for r in rows)
    assert f.groups > 1


@pytest.mark.parametrize("seed", range(20))
def test_book_at_matches_replay(tmp_path, seed):
    rng = random.Random(seed)
    rows = random_stream(rng, rng.randrange(1, 200))
    f = tickvault.open(str(write(tmp_path / "f.tvc", rows, rng.randrange(1, 40), rng.randrange(1, 150))))
    probes = [BASE_TS - 1] + [rng.choice(rows)[0] + rng.randrange(-1, 2) for _ in range(25)]
    for t in probes:
        bids, asks = replay(rows, t)
        want_b = sorted(bids.items(), reverse=True)
        want_a = sorted(asks.items())
        for depth in (0, rng.randrange(1, 15)):
            got_b, got_a = as_levels(f.book_at(t, depth))
            n = depth or None
            assert got_b == want_b[:n]
            assert got_a == want_a[:n]


def test_book_at_columns(stream):
    path, rows = stream
    t = f_mid = rows[len(rows) // 2][0]
    book = tickvault.open(str(path)).book_at(f_mid, depth=5)
    assert book.schema.names == ["side", "level", "price", "size"]
    assert book.schema.field("price").type == pa.int64()
    meta = book.schema.metadata
    assert meta[b"tickvault.scale"] == b"8"
    assert meta[b"tickvault.at"] == str(t).encode()
    d = book.to_pydict()
    bid_levels = [lv for s, lv in zip(d["side"], d["level"]) if s == 0]
    assert bid_levels == list(range(len(bid_levels)))


@pytest.mark.parametrize("seed", range(10))
def test_scan_matches_rows(tmp_path, seed):
    rng = random.Random(100 + seed)
    rows = random_stream(rng, rng.randrange(1, 200))
    f = tickvault.open(str(write(tmp_path / "f.tvc", rows, rng.randrange(1, 40))))
    # Time keys: running max of recv_ts.
    keys, k = [], None
    for r in rows:
        k = r[0] if k is None else max(k, r[0])
        keys.append(k)
    for _ in range(10):
        a, b = sorted(rng.choice(keys) + rng.randrange(-1, 2) for _ in range(2))
        want = [r for r, key in zip(rows, keys) if a <= key <= b]
        got = f.scan(a, b, threads=rng.randrange(0, 4))
        d = got.drop_columns(["recv_ts", "exchange_ts"]).to_pydict()
        assert got.num_rows == len(want)
        assert got.column("recv_ts").cast(pa.int64()).to_pylist() == [r[0] for r in want]
        assert d["side"] == [r[1] for r in want]
        assert d["price"] == [r[2] for r in want]
        assert d["size"] == [r[3] for r in want]
        assert d["flags"] == [r[4] for r in want]


def test_scan_unbounded_and_columns(stream):
    path, rows = stream
    f = tickvault.open(str(path))
    t = f.scan(columns=["price", "size"])
    assert t.schema.names == ["price", "size"]
    assert t.num_rows == len(rows)
    assert t.column("price").to_pylist() == [r[2] for r in rows]
    assert f.scan(columns=["recv_ts"]).schema.field("recv_ts").type == pa.timestamp("ns", "UTC")


def test_scan_empty_range(stream):
    path, _ = stream
    t = tickvault.open(str(path)).scan(0, 1)
    assert t.num_rows == 0
    assert t.schema.names == list(tickvault.SCAN_COLUMNS)


def test_zero_copy(stream):
    path, _ = stream
    f = tickvault.open(str(path))
    natives = f.scan_batches(columns=["recv_ts", "price", "size"])
    for nb in natives:
        rb = pa.record_batch(nb)
        for name in ("recv_ts", "price", "size"):
            arr = rb.column(name)
            # Arrow's buffer is the decoder's vector (sliced by offset), not a copy.
            assert arr.buffers()[1].address == nb.buffer_address(name)


def test_tables_outlive_file(stream, tmp_path):
    path, rows = stream
    f = tickvault.open(str(path))
    scan = f.scan()
    book = f.book_at(rows[-1][0])
    f.close()
    assert f.closed
    os.remove(path)
    gc.collect()
    assert scan.column("price").to_pylist() == [r[2] for r in rows]
    assert book.num_rows > 0
    with pytest.raises(tickvault.TickVaultError, match="closed"):
        f.book_at(0)


def test_context_manager(stream):
    path, _ = stream
    with tickvault.open(str(path)) as f:
        assert not f.closed
    assert f.closed


def test_errors(tmp_path):
    with pytest.raises(tickvault.TickVaultError):
        tickvault.open(str(tmp_path / "missing.tvc"))
    bad = tmp_path / "bad.tvc"
    bad.write_bytes(b"not a tvc file at all, just some bytes padding padding")
    with pytest.raises(tickvault.TickVaultError):
        tickvault.open(str(bad))
    f = tickvault.open(str(write(tmp_path / "f.tvc", random_stream(random.Random(1), 5))))
    with pytest.raises(ValueError, match="unknown column"):
        f.scan(columns=["nope"])
    with pytest.raises(ValueError, match="twice"):
        f.scan(columns=["price", "price"])
    with pytest.raises(ValueError):
        f.book_at(0, depth=-1)


def test_to_ns():
    assert tickvault.to_ns(5) == 5
    assert tickvault.to_ns("123") == 123
    assert tickvault.to_ns("1970-01-01T00:00:01Z") == 10**9
    assert tickvault.to_ns("1970-01-01T00:00:00.000000001Z") == 1
    assert tickvault.to_ns("1970-01-01 00:00:01.5") == 1_500_000_000
    assert tickvault.to_ns("1970-01-01T01:00:00+01:00") == 0
    assert tickvault.to_ns(dt.datetime(1970, 1, 1, 0, 0, 2, 3, tzinfo=dt.timezone.utc)) == 2_000_003_000
    with pytest.raises(ValueError):
        tickvault.to_ns("1970-01-01T00:00:00.1234567891Z")
    with pytest.raises(TypeError):
        tickvault.to_ns(1.5)


def test_to_decimal():
    assert tickvault.to_decimal(4528520000000) == Decimal("45285.2")
    assert tickvault.to_decimal(1) == Decimal("0.00000001")
    assert tickvault.to_decimal(0) == 0
    assert tickvault.to_decimal(152_000_000_000) == Decimal(1520)


def test_format_fixed():
    # Same text as tv-col (tv::format_fixed): trailing zeros trimmed, no exponent.
    assert tickvault.format_fixed(152_000_000_000) == "1520"
    assert tickvault.format_fixed(4528520000000) == "45285.2"
    assert tickvault.format_fixed(1) == "0.00000001"
    assert tickvault.format_fixed(0) == "0"
    assert tickvault.format_fixed(-150_000_000) == "-1.5"


# Against the recorded data and tv-col's ground truth (full replay), when available:
# TV_TVC_DIR=<dir of .tvc files> TV_COL=<tv-col binary>.
TVC_DIR = os.environ.get("TV_TVC_DIR")
TV_COL = os.environ.get("TV_COL") or shutil.which("tv-col")


@pytest.mark.skipif(not (TVC_DIR and TV_COL), reason="set TV_TVC_DIR and TV_COL")
def test_real_data_matches_tv_col():
    rng = random.Random(42)
    files = sorted(Path(TVC_DIR).rglob("*.tvc"))
    assert files
    for path in files:
        f = tickvault.open(str(path))
        for _ in range(3):
            t = rng.randrange(f.first_ts, f.last_ts)
            out = subprocess.run(
                [TV_COL, "query", "book", str(path), "--at", str(t), "--depth", "25"],
                check=True, capture_output=True, text=True,
            ).stdout
            truth = json.loads(out)
            got_b, got_a = as_levels(f.book_at(t, depth=25))
            fmt = lambda lv: [[tickvault.format_fixed(p), tickvault.format_fixed(s)] for p, s in lv]
            assert fmt(got_b) == truth["bids"], (path, t)
            assert fmt(got_a) == truth["asks"], (path, t)
