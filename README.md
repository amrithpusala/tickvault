# TickVault

A C++23 recorder for live L2 order books from Kraken, OKX and Coinbase. It verifies the books as they arrive and stores every frame in crash-safe segment files. See `CLAUDE.md` for the project goals and standards. `docs/feeds.md` has the feed specs, checked against the official docs and live data, and `docs/decisions.md` records design decisions.

## Build

You need GCC 13+, Clang 17+ or Apple Clang 16+, plus CMake 3.25+, Ninja and vcpkg (`VCPKG_ROOT`, default `~/vcpkg`).

```sh
make build     # debug build (vcpkg installs dependencies on first configure)
make test      # unit and property tests
make asan      # tests under AddressSanitizer
make ubsan     # tests under UndefinedBehaviorSanitizer
make tidy      # clang-tidy (warnings are errors)
make lint      # clang-format check (pinned 23.1.8 via uvx)
make release
```

## Run

```sh
make run                                              # six default feeds -> ./data, metrics on :9100
./build/release/apps/tv-recorder/tv-recorder --config config/tickvault.example.toml
./build/release/apps/tv-recorder/tv-recorder --run-for 1800   # soak test, then clean shutdown
./build/release/apps/tv-recorder/tv-inspect data              # verify every segment
```

SIGINT and SIGTERM flush, fsync and close every segment before exiting.

## What it records

For each feed, two hourly (UTC) segment streams are written under `data/`:

- `raw/<exchange>/<symbol>/<YYYY-MM-DD>/<HH>.seg`: every websocket frame exactly as received, batched into zstd blocks. This is the source of truth for replay and benchmarks.
- `events/<exchange>/<symbol>/<YYYY-MM-DD>/<HH>.seg`: one normalized `BookEvent` per price-level change, with fixed-point prices and sizes and batch/snapshot flags. The event stream alone rebuilds the book. Levels dropped by Kraken's depth truncation are written as explicit deletes.

Every record is `[len][crc32c][payload]`. On restart, a torn final record is detected and truncated.

## Integrity

| Venue    | Check                                          | On failure            |
|----------|------------------------------------------------|-----------------------|
| Kraken   | CRC32 of the top 10 levels on every message    | reconnect, new snapshot |
| OKX      | `seqId`/`prevSeqId` chain (OKX's checksum is deprecated) | reconnect, new snapshot |
| Coinbase | per-connection `sequence_num` + 1              | reconnect, new snapshot |

## Metrics (`:9100/metrics`)

`tv_frames_total` (use `rate()` for messages/sec), `tv_book_messages_total`, `tv_sequence_gaps_total`,
`tv_checksum_checks_total`, `tv_checksum_failures_total`, `tv_reconnects_total`, `tv_resyncs_total`,
`tv_bytes_written_total{kind}`, `tv_storage_dropped_total`, `tv_feed_connected`,
`tv_process_resident_memory_bytes`, `tv_storage_queue_bytes`. All per-feed metrics are labeled by
`exchange` and `symbol`.

## Phase 1 results (local, 2026-12-21)

A 30-minute live run with all 6 feeds:

- Zero warnings or errors, and therefore no checksum failures, gaps, resyncs, reconnects or dropped writes.
- 3,185,578 events and 787,370 raw frames written, 224 MB in total.
- `tv-inspect` reports all 12 segments intact.
- In the 60 s smoke run, RSS was 76 MB.

## Columnar format (Phases 3 and 3b)

`libs/tv-format` stores one feed per `.tvc` file, split into row groups of about 4096 events. Each group holds seven zstd chunks: meta, recv_ts, exchange_ts, price, size, seq and a book snapshot.

- **Integer encodings:** each integer chunk picks its smallest transform when written: delta, delta-of-delta, delta against the previous price on the same side, or relative to recv_ts. Each is scaled by the chunk's GCD.
- **Stream body:** the values are stored as one length nibble per value plus the value bytes, which decodes without a branch per byte.
- **Checksums:** a CRC32C covers every chunk and the footer.

The layout is specified in `libs/tv-format/include/tv/format/file.hpp` and `column.hpp`.

```sh
tv-col convert --out tvc data/events        # .seg / .seg.zst -> .tvc, read back and compared
tv-col convert --keyframe-rows 262144 ...   # archive layout: smaller, slower full-depth book_at
tv-col verify --kraken-precision BTC/USD=1:8 --kraken-precision ETH/USD=2:8 tvc
tv-col info tvc                             # bytes per chunk, encodings chosen
tv-col scan --threads 0 FILE T0 T1          # time-range aggregate on every CPU
make bench DATA=<data dir>                  # book_at latency, decode/encode throughput
make eval DATA=<data dir>                   # vs Parquet+zstd and DuckDB (eval/README.md)
```

`book_at(t, depth)` returns the exact book at any time `t` (`reconstruct.hpp`).

- **Snapshots:** each group stores either the full book before it (a keyframe) or a diff: the levels the previous group changed, with their new sizes.
- **Query:** `book_at` takes the group holding `t`, merges its keyframe and the diffs since in one pass, then replays the group's events up to `t`.
- **When the writer stores a full book:** when the diff wouldn't be smaller (Kraken's and OKX's shallow books), after a snapshot message, and every `keyframe_rows` rows. The default is 65,536.

Scans decode row groups on several threads (`scan.hpp`).

### Results (30-minute recording, 6 feeds, 3,185,578 events; Apple M-series laptop, 10 CPUs, 2026-12-22)

Every number below comes from the Phase 1 acceptance run of 2026-12-21, which is kept at `~/counterflow-data/run-2026-12-21`. That directory holds the `events/` and `raw/` segments of all six feeds, checked with `tv-inspect`. To reproduce the numbers:

```sh
make bench DATA=~/counterflow-data/run-2026-12-21   # book_at, decode/encode -> runs/<time>/bench*.json
make eval  DATA=~/counterflow-data/run-2026-12-21   # size, verify, scans vs DuckDB -> runs/<time>/eval/
```

Latencies vary from run to run on a laptop, so compare runs from the same machine.

**Integrity**, from the columnar files: 681,444 Kraken CRC32 checks with 0 failures and 34,406 OKX seq links with 0 breaks. The book before every group equals the replayed book, and every random `book_at` probe matches a full replay.

**Size**, in bytes per event, with zstd 3 for every compressed format:

| | `.seg.zst` (9) | Parquet default | Parquet tuned | TickVault | TickVault archive¹ | TickVault without snapshots² |
|---|---:|---:|---:|---:|---:|---:|
| all feeds | 13.37 | 7.69 | 9.61 | **5.99** | **5.49** | 4.88 |
| coinbase/BTC-USD | 11.61 | 5.80 | 8.50 | 7.10 | **5.35** | 4.07 |
| coinbase/ETH-USD | 11.23 | 5.96 | 7.90 | 5.61 | **4.86** | 3.98 |
| kraken/BTC-USD | 16.48 | 10.61 | 12.12 | **6.63** | 6.63 | 6.40 |
| okx/BTC-USDT | 11.13 | 4.94 | 6.89 | **3.85** | 3.84 | 3.41 |

¹ A full book every 262,144 rows instead of 65,536.
² Events only. Parquet stores no reconstruction index.

**`book_at` p99** in µs, at full depth / top 100 / top 10. Each figure is the median of four runs; the range across runs is in brackets.

| feed | default layout | archive layout, full depth (1 run) |
|---|---|---:|
| coinbase/BTC-USD | 959 [896-1,344] / 951 / 924 | 2,256 |
| coinbase/ETH-USD | 633 [586-635] / 585 / 694 | 1,023 |
| kraken/BTC-USD | 360 [351-591] / 222 / 226 | 228 |
| kraken/ETH-USD | 304 [284-1,083] / 249 / 254 | 242 |
| okx/BTC-USDT | 380 [363-660] / 446 / 383 | 961 |
| okx/ETH-USDT | 336 [326-349] / 352 / 338 | 789 |

**Time-range scan**: `count, sum(size), min/max(price)` over a recv_ts range. Each number is the median of 20 runs, and every result matches DuckDB on the Parquet files exactly. The ratios compare against the faster of the two Parquet layouts.

| range | TickVault, 1 thread | vs DuckDB, 1 thread | TickVault, 10 threads | vs DuckDB, 10 threads |
|---|---:|---|---:|---|
| 1 minute | 0.16-0.34 ms | TickVault 3.4-5.5x faster | 0.12-0.25 ms | TickVault 5.2-11x faster |
| 10 minutes | 1.3-3.2 ms | TickVault 1.15-1.9x faster | 0.35-1.0 ms | TickVault 1.8-4.5x faster |
| whole file | 4.1-11.2 ms | **DuckDB faster on 5 of 6 feeds, by 1.0-1.5x**; TickVault 1.1-1.2x faster on Coinbase BTC | 0.81-2.1 ms | TickVault 1.2-2.5x faster |

Ranges cover both eval runs (`runs/<time>/eval/results.md`). Decoding every column runs at 48-76M events/s.

### Phase 3 → 3b

| | Phase 3 | Phase 3b |
|---|---|---|
| Size, all feeds (bytes per event) | 6.02 | 5.99 (archive: 5.49) |
| Size, Coinbase BTC-USD vs Parquet's 5.80 | 7.29 | 7.10 (archive: **5.35**) |
| `book_at` p99, full-depth Coinbase BTC | 4.6-5.4 ms | 0.90-1.34 ms |
| Whole-file scan, 1 thread | DuckDB 1.6-2.0x faster | DuckDB up to 1.5x faster on 5 of 6 feeds (one tie); TickVault wins Coinbase BTC |
| Whole-file scan, 10 threads | DuckDB 3.8-6.7x faster | TickVault 1.2-2.5x faster |
| Encoding | 4.5-7.2M events/s | 3.4-5.7M events/s |

**What still misses:**
- **Size and latency at once on Coinbase BTC.** The default layout keeps full-depth `book_at` near 1 ms, but Coinbase BTC is 22% larger than Parquet. The archive layout is 8% smaller than Parquet, but its full-depth p99 is 2.3 ms. Between the two, latency grows with the number of diffs a query merges. Decoding the keyframe and the diffs in parallel would bring the archive layout's latency down. So would checkpoint diffs against the keyframe every few groups, which would cap how many diffs a query merges.
- **Coinbase BTC p99 in the default layout** exceeded 1 ms in 1 of 4 runs (1.34 ms). Its p50 is 0.65 ms.
- **Single-thread whole-file scans.** DuckDB is still faster on 5 of 6 feeds, by up to 1.5x. Integer decoding isn't the bottleneck any more. A profile of the slowest feed shows:
  - zstd decompression: about 49%
  - the serial delta-by-side prefix sums: 15%
  - the per-row aggregation loop: 14%
  - stream decoding: 14%

  Lighter compression on the hot columns would help, as would separate per-side price and size columns that allow SIMD prefix sums, and a vectorized filter and aggregate.
- **Encoding is about 25% slower.** The writer encodes every group's full book just to compare its size with the diff. Estimating the size from level counts first would avoid most of that work.
