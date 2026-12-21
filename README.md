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
