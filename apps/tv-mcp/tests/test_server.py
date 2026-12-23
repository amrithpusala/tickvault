import json
import os
import random
import shutil
import subprocess
from pathlib import Path

import pytest
from mcp import Client

import tickvault
from tv_mcp.catalog import Catalog, half, iso, ratio, symbol_key
from tv_mcp.server import build_server

SNAP, END, START = 1, 2, 4
T0 = 1_797_816_400_000_000_000  # 2026-12-21T01:26:40Z
S = 10**9
E8 = 10**8


@pytest.fixture
def anyio_backend():
    return "asyncio"


def small_book(root: Path) -> Path:
    """Bids 99/98/97, asks 101/102 at T0; the 101 ask leaves at T0+10s; 100.5 ask at T0+20s.
    A far-off ask at 64,347,623.34 (seen on Coinbase) overflows int64 if price * 2e4 is
    computed in Arrow."""
    rows = [
        (T0, 0, 99, "1", SNAP | START), (T0, 0, 98, "2", SNAP), (T0, 0, 97, "4", SNAP),
        (T0, 1, 101, "0.5", SNAP), (T0, 1, 102, "3", SNAP),
        (T0, 1, 64_347_623.34, "0.0001", SNAP | END),
        (T0 + 10 * S, 1, 101, "0", START | END),
        (T0 + 20 * S, 1, 100.5, "7", START | END),
    ]
    path = root / "kraken" / "BTC-USD" / "2026-12-21" / "01.tvc"
    path.parent.mkdir(parents=True)
    tickvault.write_tvc(
        str(path), "kraken", "BTC/USD", [r[0] for r in rows], [r[1] for r in rows],
        [int(round(r[2] * 100)) * 10**6 for r in rows], [int(float(r[3]) * E8) for r in rows],
        [r[4] for r in rows], 2, 4,
    )
    return root


@pytest.fixture
async def client(tmp_path):
    async with Client(build_server(Catalog(small_book(tmp_path))), raise_exceptions=True) as c:
        yield c


async def call(c, tool, **args):
    r = await c.call_tool(tool, args)
    assert not r.is_error, r.content[0].text
    return r.structured_content


def test_helpers():
    assert half(99 * E8, 102 * E8) == "100.5"
    assert half(100 * E8, 100 * E8 + 1) == "100.000000005"
    assert ratio(650_000_000, 3) == "2.166666666666"
    assert ratio(-1, 2) == "-0.000000005000"
    assert symbol_key("btc/usd") == symbol_key("BTC-USD") == "BTCUSD"
    assert iso(T0) == "2026-12-21T01:26:40Z"
    assert iso(T0 + 1) == "2026-12-21T01:26:40.000000001Z"


@pytest.mark.anyio
async def test_tools_listed(client):
    tools = {t.name: t for t in (await client.list_tools()).tools}
    assert set(tools) == {
        "list_feeds_and_time_ranges", "get_book", "get_mid_price", "get_spread_series",
        "get_volume_at_levels",
    }
    for t in tools.values():
        assert t.output_schema is not None, t.name


@pytest.mark.anyio
async def test_list_feeds(client):
    feeds = (await call(client, "list_feeds_and_time_ranges"))["feeds"]
    assert feeds == [{
        "exchange": "kraken", "symbol": "BTC/USD", "first_ts": "2026-12-21T01:26:40Z",
        "last_ts": "2026-12-21T01:27:00Z", "first_ts_ns": T0, "last_ts_ns": T0 + 20 * S,
        "events": 8, "files": 1,
    }]


@pytest.mark.anyio
async def test_book_and_mid(client):
    b = await call(client, "get_book", exchange="kraken", symbol="btc-usd",
                   ts="2026-12-21T01:26:45Z", depth=2)
    assert b["bids"] == [{"price": "99", "size": "1"}, {"price": "98", "size": "2"}]
    assert b["asks"] == [{"price": "101", "size": "0.5"}, {"price": "102", "size": "3"}]
    assert (b["mid"], b["spread"]) == ("100", "2")
    m = await call(client, "get_mid_price", exchange="Kraken", symbol="BTC/USD",
                   ts=str(T0 + 10 * S))
    assert (m["best_bid"], m["best_ask"], m["mid"], m["spread"]) == ("99", "102", "100.5", "3")
    assert m["best_ask_size"] == "3"


@pytest.mark.anyio
async def test_spread_series(client):
    r = await call(client, "get_spread_series", exchange="kraken", symbol="BTC/USD",
                   start=str(T0), end=str(T0 + 20 * S), step_seconds="10")
    assert [p["spread"] for p in r["points"]] == ["2", "3", "1.5"]
    assert r["stats"] == {
        "n": 3, "mean_spread": "2.166666666666", "min_spread": "1.5",
        "min_spread_at": "2026-12-21T01:27:00Z", "max_spread": "3",
        "max_spread_at": "2026-12-21T01:26:50Z",
    }


@pytest.mark.anyio
async def test_volume(client):
    ts = str(T0 + 5 * S)
    v = await call(client, "get_volume_at_levels", exchange="kraken", symbol="BTC/USD", ts=ts,
                   levels=2)
    assert (v["bid_volume"], v["ask_volume"], v["total_volume"]) == ("3", "3.5", "6.5")
    # Mid 100: 200 bps reaches 98 and 102, 199 doesn't.
    v = await call(client, "get_volume_at_levels", exchange="kraken", symbol="BTC/USD", ts=ts,
                   within_bps=200)
    assert (v["bid_volume"], v["ask_volume"]) == ("3", "3.5")
    v = await call(client, "get_volume_at_levels", exchange="kraken", symbol="BTC/USD", ts=ts,
                   within_bps=199)
    assert (v["bid_volume"], v["ask_volume"], v["bid_levels_counted"]) == ("1", "0.5", 1)


@pytest.mark.anyio
@pytest.mark.parametrize("tool,args,message", [
    ("get_mid_price", {"exchange": "okx", "symbol": "BTC-USDT", "ts": str(T0)}, "no feed"),
    ("get_mid_price", {"exchange": "kraken", "symbol": "BTC/USD", "ts": "2020-01-01T00:00:00Z"},
     "outside the recording"),
    ("get_mid_price", {"exchange": "kraken", "symbol": "BTC/USD", "ts": "yesterday"},
     "bad timestamp"),
    ("get_volume_at_levels",
     {"exchange": "kraken", "symbol": "BTC/USD", "ts": str(T0), "levels": 2, "within_bps": 5},
     "exactly one"),
    ("get_spread_series",
     {"exchange": "kraken", "symbol": "BTC/USD", "start": str(T0), "end": str(T0 + 20 * S),
      "step_seconds": "0.000001"}, "at most"),
])
async def test_errors_reach_the_model(client, tool, args, message):
    r = await client.call_tool(tool, args)
    assert r.is_error
    assert message in r.content[0].text


# Against the recorded data and tv-col's ground truth, when available:
# TV_TVC_DIR=<dir of .tvc files> TV_COL=<tv-col binary>.
TVC_DIR = os.environ.get("TV_TVC_DIR")
TV_COL = os.environ.get("TV_COL") or shutil.which("tv-col")


def truth(*args) -> dict:
    out = subprocess.run([TV_COL, "query", *map(str, args)], check=True, capture_output=True,
                         text=True).stdout
    return json.loads(out)


@pytest.mark.anyio
@pytest.mark.skipif(not (TVC_DIR and TV_COL), reason="set TV_TVC_DIR and TV_COL")
async def test_real_data_matches_tv_col():
    rng = random.Random(3)
    catalog = Catalog(TVC_DIR)
    async with Client(build_server(catalog), raise_exceptions=True) as c:
        for feed in catalog.feeds.values():
            path = feed.files[0].path
            ex, sym = feed.exchange, feed.symbol
            for _ in range(3):
                t = rng.randrange(feed.first_ts, feed.last_ts)
                m = await call(c, "get_mid_price", exchange=ex, symbol=sym, ts=str(t))
                want = truth("mid", path, "--at", t)
                assert [m[k] for k in ("best_bid", "best_ask", "mid", "spread")] == [
                    want[k] for k in ("best_bid", "best_ask", "mid", "spread")]
                b = await call(c, "get_book", exchange=ex, symbol=sym, ts=str(t), depth=10)
                want = truth("book", path, "--at", t, "--depth", 10)
                assert [[x["price"], x["size"]] for x in b["bids"]] == want["bids"]
                assert [[x["price"], x["size"]] for x in b["asks"]] == want["asks"]
                for kind, n in (("levels", rng.randrange(1, 50)), ("bps", rng.randrange(0, 50))):
                    arg = {"levels": n} if kind == "levels" else {"within_bps": n}
                    v = await call(c, "get_volume_at_levels", exchange=ex, symbol=sym, ts=str(t),
                                   **arg)
                    want = truth("volume", path, "--at", t, f"--{kind}", n)
                    for k in ("bid_volume", "ask_volume", "bid_levels_counted",
                              "ask_levels_counted"):
                        assert v[k] == want[k], (ex, sym, t, kind, n, k)
            t0 = rng.randrange(feed.first_ts, feed.last_ts - 300 * S)
            r = await call(c, "get_spread_series", exchange=ex, symbol=sym, start=str(t0),
                           end=str(t0 + 300 * S), step_seconds="7.5")
            want = truth("spread", path, "--from", t0, "--to", t0 + 300 * S, "--step", 7_500_000_000)
            assert r["stats"]["n"] == want["n"]
            assert r["stats"]["mean_spread"] == want["mean_spread"]
            assert r["stats"]["max_spread"] == want["max_spread"]
            assert r["stats"]["max_spread_at"] == iso(want["max_spread_at"])
            assert [p["mid"] for p in r["points"]] == [p["mid"] for p in want["samples"]]
