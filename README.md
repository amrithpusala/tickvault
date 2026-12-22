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

## Columnar format (Phase 3)

`libs/tv-format` stores one feed per `.tvc` file. The file is split into row groups, and each group holds seven zstd chunks: meta, recv_ts, exchange_ts, price, size, seq and a book snapshot. Each integer chunk picks its smallest encoding when written: delta, delta-of-delta, delta against the previous price on the same side, or relative to recv_ts, each scaled by the chunk's GCD. A CRC32C covers every chunk and the footer. The layout is specified in `libs/tv-format/include/tv/format/file.hpp`.

```sh
tv-col convert --out tvc data/events        # .seg / .seg.zst -> .tvc, read back and compared
tv-col verify --kraken-precision BTC/USD=1:8 --kraken-precision ETH/USD=2:8 tvc
tv-col info tvc                             # bytes per chunk, encodings chosen
make bench DATA=<data dir>                  # book_at latency, decode/encode throughput
make eval DATA=<data dir>                   # vs Parquet+zstd and DuckDB (eval/README.md)
```

`book_at(t, depth)` returns the exact book at any time `t`. It loads the snapshot of the row group holding `t` and replays that group's events, at most 4096. A snapshot keeps the best 512 levels per side, and the whole side when it's shallower, so Kraken and OKX books are always complete. Coinbase books run 18k-37k levels. Every 65,536 rows a keyframe stores the full book. A depth-limited query keeps only the levels at or above the snapshot's worst stored price, which are provably exact. When too few are left, or for a full Coinbase book, it falls back to keyframe plus replay (`reconstruct.hpp`).

### Results (30-minute recording, 6 feeds, 3,185,578 events; Apple M-series laptop, 2026-12-22)

Integrity, from the columnar files: 681,444 Kraken CRC32 checks with 0 failures, 34,406 OKX seq links with 0 breaks, every snapshot equal to the replayed book, and 5,400 `book_at` probes matching a full replay.

**Size**, in bytes per event (zstd 3 for every compressed format):

| | row `.seg` | `.seg.zst` (9) | Parquet default | Parquet tuned | TickVault | TickVault archive¹ | TickVault without snapshots² |
|---|---:|---:|---:|---:|---:|---:|---:|
| all feeds | 58.78 | 13.37 | 7.69 | 9.61 | **6.02** | 5.22 | 4.71 |
| coinbase/BTC-USD | 53.00 | 11.61 | **5.80** | 8.50 | 7.29 | 6.17 | 3.87 |
| kraken/BTC-USD | 57.00 | 16.48 | 10.61 | 12.12 | **6.45** | 6.05 | 6.23 |
| okx/BTC-USDT | 70.00 | 11.13 | 4.94 | 6.89 | **3.86** | 3.00 | 3.20 |

¹ 65,536-row groups, so every group is a keyframe: smaller, but `book_at` is slower.
² Events only, the like-for-like comparison with Parquet, which stores no reconstruction index.

TickVault is 22% smaller than Parquet over all feeds and 2.2x smaller than the `.seg.zst` files retention keeps today. **It is larger than Parquet on Coinbase BTC-USD** (7.29 vs 5.80 bytes per event). The events alone take 3.87, 33% less than Parquet. The 37k-level keyframe snapshots add the rest. Coinbase ETH-USD is a tie (5.95 vs 5.96). Delta-of-delta never won a timestamp chunk: events within one message share a timestamp, so plain delta is mostly zeros.

**`book_at` p99** in µs. Random times, one open reader, page cache warm. p50 is 150-220 µs wherever the group's own snapshot is enough.

| feed | full depth | top 100 | top 10 |
|---|---:|---:|---:|
| coinbase/BTC-USD | **5,434** (keyframe path 94%) | 788 | 782 |
| coinbase/ETH-USD | **4,584** (keyframe path 94%) | 517 | 579 |
| kraken/BTC-USD | 896 | 1,351³ | 615 |
| kraken/ETH-USD | 495 | 462 | 340 |
| okx/BTC-USDT | 375 | 248 | 334 |
| okx/ETH-USDT | 513 | 343 | 412 |

³ Kraken's top 100 runs exactly the same code as its full depth. The previous run measured 0.25 ms; this one is laptop noise and still needs confirming on the VM.

**The goal of under 1 ms p99 is met for every Kraken and OKX query and for Coinbase up to top 100. It is not met for full-depth Coinbase books**, which take 4.6-5.4 ms. Ways to close it:
- Keep decoded keyframes in memory (an LRU in `Reconstructor`). A long-lived query server pays the keyframe cost once.
- Store keyframes more often. The keyframe snapshots are why Coinbase is larger than Parquet, so this trades directly against size.

**Time-range scan** (`count, sum(size), min/max(price)` over a recv_ts range), median of 20 runs:

| range | TickVault, 1 thread | best DuckDB, 1 thread | best DuckDB, 10 threads |
|---|---|---|---|
| 1 minute | 0.2-0.4 ms | 2.4-3.9x slower | 2.6-5.1x slower |
| 10 minutes | 1.8-4.1 ms | about even (0.93-1.29x TickVault's time) | **1.3-1.9x faster** |
| whole file (30 min) | 5.7-13.4 ms | **1.6-2.0x faster** | **3.8-6.7x faster** |

TickVault wins short ranges because its 4096-row groups prune tightly and it decodes only the four columns the query reads. **DuckDB wins long scans**: it decodes about 2x faster per row on one thread and parallelizes. Profiling shows half of TickVault's scan time in LEB128 varint decoding, which mispredicts branches on variable-length sizes. An unchecked fast path for the varint loop made no measurable difference and was reverted. What would close the gap:
- Switch the int chunks to bit-packed blocks: fixed width per block of 128 values, as in Parquet's DELTA_BINARY_PACKED or FastPFor. They decode branch-free and vectorize.
- Decode row groups on several threads.

Full tables are in `runs/<time>/eval/results.md`.
