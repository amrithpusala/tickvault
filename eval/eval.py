# /// script
# requires-python = ">=3.11"
# dependencies = ["pyarrow>=18", "duckdb>=1.1", "numpy>=2", "zstandard>=0.23"]
# ///
"""TickVault columnar format vs Parquet+zstd (size) and DuckDB on Parquet (time-range scans).

    uv run --script eval/eval.py --data DATA_DIR --tv-col build/release/apps/tv-col/tv-col

DATA_DIR is a recorder data directory (its events/ tree of .seg or .seg.zst files). Writes
results.json and results.md to --out and prints the markdown. See eval/README.md.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import platform
import statistics
import subprocess
import sys
import time
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import zstandard

# tv-col export-flat row layout (little endian, 56 bytes).
FLAT = np.dtype(
    [
        ("recv_ts", "<i8"),
        ("exchange_ts", "<i8"),
        ("price", "<i8"),
        ("size", "<i8"),
        ("side", "u1"),
        ("flags", "u1"),
        ("seq_tag", "u1"),
        ("_pad", "V5"),
        ("seq_a", "<u8"),
        ("seq_b", "<i8"),
    ]
)
assert FLAT.itemsize == 56

INT_COLUMNS = ["recv_ts", "exchange_ts", "price", "size", "seq_a", "seq_b"]
QUERY = (
    "SELECT count(*), sum(size), min(price), max(price) FROM read_parquet(?) "
    "WHERE recv_ts BETWEEN ? AND ?"
)


def run(cmd: list[str]) -> str:
    res = subprocess.run(cmd, check=True, capture_output=True, text=True)
    return res.stdout


def find_segments(data: Path) -> list[Path]:
    root = data / "events"
    segs = sorted(p for p in root.rglob("*") if p.name.endswith((".seg", ".seg.zst")))
    if not segs:
        sys.exit(f"no events segments under {root}")
    return segs


def feed_of(seg: Path) -> str:
    # .../events/<exchange>/<symbol>/<date>/<HH>.seg
    return f"{seg.parts[-4]}/{seg.parts[-3]}"


def tvc_path(root: Path, seg: Path) -> Path:
    return root / seg.parts[-4] / seg.parts[-3] / seg.parts[-2] / (seg.name.split(".")[0] + ".tvc")


def to_table(flat: np.ndarray, exchange: str, symbol: str) -> pa.Table:
    n = len(flat)
    cols = {
        "exchange": pa.DictionaryArray.from_arrays(
            pa.array(np.zeros(n, dtype=np.int8)), pa.array([exchange])
        ),
        "symbol": pa.DictionaryArray.from_arrays(
            pa.array(np.zeros(n, dtype=np.int8)), pa.array([symbol])
        ),
    }
    for name in ["recv_ts", "exchange_ts", "side", "price", "size", "flags", "seq_tag", "seq_a", "seq_b"]:
        cols[name] = pa.array(np.ascontiguousarray(flat[name]))
    return pa.table(cols)


def write_parquet(table: pa.Table, path: Path, variant: str, level: int) -> None:
    if variant == "default":
        # pyarrow defaults (dictionary + RLE, PLAIN fallback, 1Mi-row groups), zstd at `level`.
        pq.write_table(table, path, compression="zstd", compression_level=level)
    elif variant == "tuned":
        # The strongest settings we found for this data: delta encodings for the integer
        # columns, dictionary only for the small ones, 64k-row groups with statistics.
        pq.write_table(
            table,
            path,
            compression="zstd",
            compression_level=level,
            use_dictionary=["exchange", "symbol", "side", "flags", "seq_tag"],
            column_encoding={c: "DELTA_BINARY_PACKED" for c in INT_COLUMNS},
            row_group_size=65_536,
            write_statistics=True,
        )
    else:
        raise ValueError(variant)


def check_parquet(path: Path, flat: np.ndarray) -> None:
    t = pq.read_table(path)
    for name in ["recv_ts", "exchange_ts", "price", "size", "side", "flags", "seq_tag", "seq_a", "seq_b"]:
        if not np.array_equal(t[name].to_numpy(), flat[name]):
            sys.exit(f"parquet round trip differs in {name}: {path}")


def time_duckdb(con, path: Path, t0: int, t1: int, repeat: int) -> tuple[tuple, list[float]]:
    con.execute(QUERY, [str(path), t0, t1]).fetchall()  # warm-up
    times = []
    row = None
    for _ in range(repeat):
        start = time.perf_counter()
        row = con.execute(QUERY, [str(path), t0, t1]).fetchall()[0]
        times.append((time.perf_counter() - start) * 1e6)
    return row, times


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", type=Path, required=True)
    ap.add_argument("--tv-col", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--level", type=int, default=3, help="zstd level for every compressed format")
    ap.add_argument("--repeat", type=int, default=20, help="timed runs per scan")
    ap.add_argument("--kraken-precision", action="append", default=[],
                    help="SYMBOL=P:Q for tv-col verify (Kraken instrument display precision)")
    args = ap.parse_args()

    out = args.out
    out.mkdir(parents=True, exist_ok=True)
    tv = str(args.tv_col.resolve())
    segs = find_segments(args.data)

    # TickVault: the default layout (a full book every 65,536 rows: book_at under 1 ms) and an
    # archive layout with a full book every 262,144 rows (smaller, slower full-depth book_at).
    layouts = {
        "tvc": ["--level", str(args.level)],
        "tvc_archive": ["--level", str(args.level), "--keyframe-rows", "262144"],
    }
    for name, opts in layouts.items():
        print(f"converting ({name}) ...", file=sys.stderr)
        run([tv, "convert", *opts, "--out", str(out / name), *map(str, segs)])

    cctx = zstandard.ZstdCompressor(level=9)
    feeds = []
    for seg in segs:
        feed = feed_of(seg)
        print(f"baselines {feed} ...", file=sys.stderr)
        flat_path = out / "flat" / (feed.replace("/", "_") + ".bin")
        flat_path.parent.mkdir(parents=True, exist_ok=True)
        meta = json.loads(run([tv, "export-flat", str(seg), str(flat_path)]))
        flat = np.fromfile(flat_path, dtype=FLAT)
        table = to_table(flat, meta["exchange"], meta["symbol"])

        sizes = {"seg": seg.stat().st_size}
        raw = seg.read_bytes()
        if seg.name.endswith(".zst"):
            sizes["seg_zst9"] = sizes["seg"]
            raw = zstandard.ZstdDecompressor().decompress(raw)
            sizes["seg"] = len(raw)
        else:
            sizes["seg_zst9"] = len(cctx.compress(raw))
        pq_paths = {}
        for variant in ["default", "tuned"]:
            p = out / "parquet" / variant / (feed.replace("/", "_") + ".parquet")
            p.parent.mkdir(parents=True, exist_ok=True)
            write_parquet(table, p, variant, args.level)
            check_parquet(p, flat)
            sizes[f"parquet_{variant}"] = p.stat().st_size
            pq_paths[variant] = p
        for name in layouts:
            sizes[name] = tvc_path(out / name, seg).stat().st_size
        # Bytes excluding book snapshots: the cost of the events alone, comparable with
        # Parquet, which has no reconstruction index.
        info = run([tv, "info", str(tvc_path(out / "tvc", seg))])
        snap = next(int(w.split("=")[1]) for line in info.splitlines() if "snapshot:" in line
                    for w in line.split() if w.startswith("stored="))
        sizes["tvc_no_snapshots"] = sizes["tvc"] - snap
        feeds.append(
            {
                "feed": feed,
                "events": len(flat),
                "bytes": sizes,
                "t_first": int(flat["recv_ts"].min()),
                "t_last": int(flat["recv_ts"].max()),
                "parquet": {k: str(v) for k, v in pq_paths.items()},
                "tvc": str(tvc_path(out / "tvc", seg)),
            }
        )
        flat_path.unlink()

    # Integrity of the columnar files: Kraken CRC32 per message, OKX links, snapshots, book_at.
    print("verify ...", file=sys.stderr)
    # --chain: hour files start mid-stream (no snapshot at rollover), so carry state across them.
    vcmd = [tv, "verify", "--chain", "--probes", "300"]
    for p in args.kraken_precision:
        vcmd += ["--kraken-precision", p]
    verify = subprocess.run([*vcmd, str(out / "tvc")], capture_output=True, text=True)
    verify_total = verify.stdout.strip().splitlines()[-1]
    if verify.returncode != 0:
        sys.exit("tv-col verify failed:\n" + verify.stdout)

    # Time-range scans: same query, same ranges, results must match exactly.
    print("scans ...", file=sys.stderr)
    con1 = duckdb.connect()
    con1.execute("SET threads TO 1")
    conn = duckdb.connect()
    threads = conn.execute("SELECT current_setting('threads')").fetchone()[0]
    for f in feeds:
        span = f["t_last"] - f["t_first"]
        start = f["t_first"] + span // 3
        ranges = {
            "1min": (start, start + 60 * 10**9),
            "10min": (start, start + 600 * 10**9),
            "all": (f["t_first"], f["t_last"]),
        }
        f["scans"] = {}
        for rname, (t0, t1) in ranges.items():
            tvres = json.loads(run([tv, "scan", "--repeat", str(args.repeat), f["tvc"], str(t0), str(t1)]))
            entry = {"t0": t0, "t1": t1, "tvc_median_us": tvres["median_us"], "tvc_min_us": tvres["min_us"]}
            want = (tvres["count"], tvres["sum_size"], tvres["min_price"], tvres["max_price"])
            # Every hardware thread, as DuckDB's default.
            mt = json.loads(run([tv, "scan", "--repeat", str(args.repeat), "--threads", "0",
                                 f["tvc"], str(t0), str(t1)]))
            if (mt["count"], mt["sum_size"], mt["min_price"], mt["max_price"]) != want:
                sys.exit(f"multi-threaded tv-col scan differs for {f['feed']} {rname}")
            entry["tvc_mt_median_us"] = mt["median_us"]
            entry["tvc_mt_min_us"] = mt["min_us"]
            for variant, p in f["parquet"].items():
                for label, con in [("1t", con1), (f"{threads}t", conn)]:
                    row, times = time_duckdb(con, Path(p), t0, t1, args.repeat)
                    got = (row[0], int(row[1]) if row[1] is not None else 0, row[2], row[3])
                    if got != want:
                        sys.exit(f"scan results differ for {f['feed']} {rname}: tvc {want} duckdb {got}")
                    key = f"duckdb_{variant}_{'1t' if label == '1t' else 'mt'}"
                    entry[key + "_median_us"] = statistics.median(times)
                    entry[key + "_min_us"] = min(times)
            entry["rows"] = want[0]
            f["scans"][rname] = entry

    results = {
        "generated": dt.datetime.now(dt.UTC).isoformat(timespec="seconds"),
        "data": str(args.data),
        "zstd_level": args.level,
        "repeat": args.repeat,
        "machine": {"platform": platform.platform(), "machine": platform.machine(), "cpus": os.cpu_count()},
        "versions": {"pyarrow": pa.__version__, "duckdb": duckdb.__version__, "python": platform.python_version()},
        "duckdb_threads_mt": threads,
        "verify": verify_total,
        "feeds": feeds,
    }
    (out / "results.json").write_text(json.dumps(results, indent=2))
    md = render(results)
    (out / "results.md").write_text(md)
    print(md)


def render(r: dict) -> str:
    lines = []
    L = r["zstd_level"]
    lines.append(f"Generated {r['generated']} on {r['machine']['platform']} ({r['machine']['cpus']} CPUs); "
                 f"pyarrow {r['versions']['pyarrow']}, duckdb {r['versions']['duckdb']}, zstd level {L} "
                 f"for every compressed format except .seg.zst (level 9, as tv-retention stores it).")
    lines.append("")
    lines.append("### Size (bytes per event)")
    lines.append("")
    cols = [("seg", "row .seg"), ("seg_zst9", ".seg.zst(9)"), ("parquet_default", "Parquet default"),
            ("parquet_tuned", "Parquet tuned"), ("tvc", "TickVault"), ("tvc_archive", "TickVault archive"),
            ("tvc_no_snapshots", "TickVault w/o snapshots")]
    lines.append("| feed | events | " + " | ".join(c[1] for c in cols) + " |")
    lines.append("|---|---:|" + "---:|" * len(cols))
    tot = {c[0]: 0 for c in cols}
    n_tot = 0
    for f in r["feeds"]:
        n = f["events"]
        n_tot += n
        cells = []
        for key, _ in cols:
            tot[key] += f["bytes"][key]
            cells.append(f"{f['bytes'][key] / n:.2f}")
        lines.append(f"| {f['feed']} | {n:,} | " + " | ".join(cells) + " |")
    lines.append(f"| **all** | {n_tot:,} | " + " | ".join(f"**{tot[k] / n_tot:.2f}**" for k, _ in cols) + " |")
    lines.append("")
    lines.append("Total bytes: " + ", ".join(f"{label} {tot[k]:,}" for k, label in cols) + ".")
    lines.append("")
    lines.append(f"tv-col verify: `{r['verify']}`")
    lines.append("")
    lines.append("### Time-range scan (median µs; count, sum(size), min/max(price) where recv_ts in range)")
    lines.append("")
    keys = [("tvc_median_us", "TickVault 1t"),
            ("tvc_mt_median_us", f"TickVault {r['machine']['cpus']}t"),
            ("duckdb_default_1t_median_us", "DuckDB Parquet default 1t"),
            ("duckdb_tuned_1t_median_us", "DuckDB Parquet tuned 1t"),
            ("duckdb_default_mt_median_us", f"DuckDB Parquet default {r['duckdb_threads_mt']}t"),
            ("duckdb_tuned_mt_median_us", f"DuckDB Parquet tuned {r['duckdb_threads_mt']}t")]
    lines.append("| feed | range | rows | " + " | ".join(k[1] for k in keys) + " |")
    lines.append("|---|---|---:|" + "---:|" * len(keys))
    for f in r["feeds"]:
        for rname, e in f["scans"].items():
            lines.append(f"| {f['feed']} | {rname} | {e['rows']:,} | " +
                         " | ".join(f"{e[k]:,.0f}" for k, _ in keys) + " |")
    lines.append("")
    return "\n".join(lines)


if __name__ == "__main__":
    main()
