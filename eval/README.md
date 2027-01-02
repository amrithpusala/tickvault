# eval: TickVault columnar vs Parquet+zstd and DuckDB

`make eval DATA=<recorder data dir>` runs `eval.py` with the locked dependencies
(`eval.py.lock`: pyarrow, duckdb, numpy, zstandard) and writes `results.json` and
`results.md` to `runs/<UTC time>/eval`. `make bench DATA=...` runs the C++ benchmarks
(`libs/tv-format/bench`) and writes `runs/<UTC time>/bench.json`.

## What it does

1. Converts every events segment (`.seg`, or `.seg.zst` as tv-retention stores it) with
   `tv-col convert`, in two layouts:
   - **TickVault**: the defaults (4096-row groups, a full book every 65,536 rows and diffs in
     between). `make bench` measures `book_at` on this layout.
   - **TickVault archive**: `--keyframe-rows 262144`, a full book every 262,144 rows. It's
     smaller for deep (Coinbase) books, and full-depth `book_at` is slower. `make bench` measures
     that too (`bench_archive.json`).
   `convert` reads every file back and fails on any difference from the source.
2. Builds the baselines from the same events (`tv-col export-flat` gives fixed-width rows):
   - **.seg.zst(9)**: the row segment compressed whole at zstd 9, as tv-retention stores it.
   - **Parquet default**: pyarrow defaults (dictionary + RLE, 1Mi-row groups), zstd.
   - **Parquet tuned**: DELTA_BINARY_PACKED for the int columns, dictionaries only for the small
     columns, 64k-row groups with statistics.
   Each Parquet file is read back and compared column by column with the source.
   Both Parquet files hold every field TickVault stores (exchange and symbol as dictionary
   columns, timestamps, side, price, size, flags, seq), so the comparison is lossless on both
   sides. All compressed formats use the same zstd level (`--level`, default 3).
3. Runs `tv-col verify --chain` on the TickVault files (`--chain` carries the book and the OKX link state from one hour file of a feed to the next, because the recorder rolls files without a snapshot; checks in a chain's first 10 minutes are counted as warm-up unless a snapshot came first): Kraken CRC32 after every message (with the
   instrument precisions from `KRAKEN_PRECISION`), OKX seqId/prevSeqId links, every snapshot,
   and `book_at` at 300 random times per file, at full depth and at top 10 and 100.
4. Times one query on TickVault and on DuckDB over each Parquet file:

   ```sql
   SELECT count(*), sum(size), min(price), max(price)
   FROM read_parquet(?) WHERE recv_ts BETWEEN ? AND ?
   ```

   over three ranges per feed (1 minute and 10 minutes starting a third of the way in, and the
   whole file). `tv-col scan` runs the same filter and aggregates, opening the file for every
   query as DuckDB does. The eval stops if any result differs. DuckDB and `tv-col scan` each run
   single-threaded and on every CPU (DuckDB's default; `tv-col scan --threads 0`). Thread
   start-up is inside TickVault's timing; DuckDB keeps a thread pool. Each number is the median of
   `--repeat` runs (default 20) after one warm-up, with the files in the page cache.

## Reading the results

- "TickVault w/o snapshots" is the file minus its snapshot chunks: the cost of the events
  alone. Parquet stores no reconstruction index, so this is the like-for-like column.
- Latency percentiles on a laptop jitter from run to run (the p99 of 5000 calls is the 50th
  worst). Compare runs from the same machine, and look at p50 alongside p99.

## Multi-day runs on synced data

`make scale-bench` (`infra/scripts/scale-bench.sh`) runs `make eval` and `make bench` on whole days
of the synced `.seg.zst` files. It decompresses the two newest complete days into a scratch dir
outside `~/tickvault-data`, and deletes the scratch dir when it exits (also on error or Ctrl-C).
It estimates the space from the zstd frame headers (plus a fraction for the outputs) and refuses
if free space minus that estimate is under the 20 GB floor; it checks the floor again while
staging. `ARGS=--dry-run` prints the estimate only; `ARGS='--days "2026-12-29 2026-12-30"'`
picks the days. Two days of the six feeds decompress to about 32 GB.
