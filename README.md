# TickVault

A C++23 recorder for live L2 order books from Kraken, OKX and Coinbase. It verifies the books as they arrive and stores every frame in crash-safe segment files. See `CLAUDE.md` for the project goals and standards. `docs/feeds.md` has the feed specs, checked against the official docs and live data, and `docs/decisions.md` records design decisions.

## Architecture

```mermaid
flowchart LR
  subgraph venues[Exchanges]
    K[Kraken WS v2]
    O[OKX WS v5]
    C[Coinbase level2]
  end
  subgraph rec[tv-recorder]
    WS[Boost.Beast TLS websockets] --> P[simdjson parsers]
    P --> BT["BookTracker: CRC32 / seq checks, gap → resync"]
  end
  K & O & C --> WS
  BT --> RAW[("raw/*.seg: zstd frames")]
  BT --> EV[("events/*.seg: BookEvent records, CRC32C")]
  BT -. metrics .-> PROM[Prometheus → Grafana]
  EV --> RET[tv-retention: verify, zstd, expire]
  EV --> CONV[tv-col convert]
  CONV --> TVC[(".tvc: columns + snapshots + footer")]
  TVC --> FMT["tv-format: book_at, scan"]
  FMT --> CLI["tv-col: verify, scan, query"]
  FMT --> PY["tickvault (Python, zero-copy Arrow)"]
  PY --> MCP["tv-mcp (MCP server)"]
  MCP --> AG[AI agents]
```

The recorder runs 24/7 on an OCI Ampere A1 VM (`infra/`). The columnar side runs anywhere the files are.

## Quickstart

```sh
make release                                               # C++23 build, deps via vcpkg (VCPKG_ROOT)
./build/release/apps/tv-recorder/tv-recorder --run-for 300 # record all six feeds for 5 min -> ./data
./build/release/apps/tv-recorder/tv-inspect data           # every segment intact?
./build/release/apps/tv-col/tv-col convert --out tvc data/events
./build/release/apps/tv-col/tv-col query feeds tvc         # feeds and their time ranges
./build/release/apps/tv-col/tv-col query book tvc/kraken/BTC-USD/<date>/<HH>.tvc --at <ns> --depth 5

uv pip install ./bindings/python                           # tickvault: book_at / scan as Arrow
(cd apps/tv-mcp && uv sync)                                # MCP server and its venv
claude mcp add tickvault -- $PWD/apps/tv-mcp/.venv/bin/tv-mcp --data $PWD/tvc
```

## Results

All numbers come from the 30-minute recording of 2026-12-21 (6 feeds, 3,185,578 events) on an Apple M-series laptop. Each one is reproduced with `make bench`, `make eval` or `make mcp-eval` (`DATA=<recorder data dir>`).

| Goal | Result | Report |
|---|---|---|
| Integrity: 0 checksum failures | 0 of 681,444 Kraken CRC32 checks failed; 0 of 34,406 OKX seq links broke; no gaps, resyncs or reconnects | [Phase 1](#phase-1-results-local-2026-12-21), [format eval](docs/results/format-eval-20261222T231545Z.md) |
| Smaller than Parquet+zstd | 5.99 bytes/event (archive layout: 5.49) vs 7.69 (Parquet default) | [format eval](docs/results/format-eval-20261222T231545Z.md), [second run](docs/results/format-eval-20261222T230424Z.md) |
| `book_at` < 1 ms p99 | 0.23-0.89 ms at full depth on a quiet machine (3 runs of 5000 queries). Coinbase BTC-USD (37.5k levels) is the slowest at 0.87-0.89 ms and passed 1 ms (1.4-1.8 ms) in runs made while the machine was busy | [decisions](docs/decisions.md#2026-12-23-book_at-tail-latency-roadmap-item-2) |
| Time-range scans | One thread, vs the faster Parquet file in DuckDB: 1-min ranges 4.1-5.9x faster, 10-min 1.7-2.7x, whole file 1.02-1.45x (Kraken ETH, 1.02x, is within noise). Ten threads, whole file: 1.7-2.4x faster | [format eval](docs/results/format-eval-20261224T150325Z.md), [first run](docs/results/format-eval-20261224T150245Z.md) |
| Recorder under 1 GB RSS | 76 MB (60 s smoke run); 97 MiB peak over 24 h | [Phase 1](#phase-1-results-local-2026-12-21) |
| 24 h on a 1.9 GiB VM, 6 feeds | 100% feed uptime, 33.1M Kraken CRC32 checks with 0 failures, 0 gaps, 0 resyncs, 0 dropped, peak RSS 97 MiB | [soak](docs/results/soak-2026-12-23.md) |
| Agents answer from the history | MCP 100/100; baseline without MCP **34/100** (sandbox-leak runs excluded) | [MCP eval](docs/results/mcp-eval-2026-12-23.md) |

What still misses is listed under [Phase 3 → 3b](#phase-3--3b).

Eight days on the VM (2026-12-23 to 12-30, [report](docs/results/uptime-report-2026-12-30.md), [per-day CSV](docs/results/uptime-daily-2026-12-23_to_12-30.csv)): about 961 million book updates, 99.995% feed uptime, about 215 million Kraken CRC32 checks with 0 failures, and no sequence gaps, resyncs or dropped items. One 6-second restart, caused by an OS upgrade, is written up in the report.

The recorder's Grafana dashboard on the VM, last 24 hours at 2026-12-26 21:30 UTC (about two days
into the continuous run): 6 of 6 feeds connected, 0 checksum failures, 0 gaps, 0 dropped, RSS about
70 MiB. The few spikes in "Integrity events" are clean reconnects.

![Grafana dashboard, 24 h](docs/img/grafana-2026-12-26.png)

## Design decisions

`docs/decisions.md` records each decision with its reason and the measurements behind it:

- [2026-12-20: C++23, not C++20](docs/decisions.md#2026-12-20-c23-not-c20)
- [2026-12-20: Add spdlog and toml++](docs/decisions.md#2026-12-20-add-spdlog-and-toml)
- [2026-12-20: Build for both aarch64 and x86_64 Linux](docs/decisions.md#2026-12-20-build-for-both-aarch64-and-x86_64-linux)
- [2026-12-20: Local toolchain via Homebrew and ~/vcpkg](docs/decisions.md#2026-12-20-local-toolchain-via-homebrew-and-vcpkg)
- [2026-12-20: Integrity and pair choices (carried over from the Rust plan)](docs/decisions.md#2026-12-20-integrity-and-pair-choices-carried-over-from-the-rust-plan)
- [Follow-ups for the next session (recorded 2026-12-21)](docs/decisions.md#follow-ups-for-the-next-session-recorded-2026-12-21)
- [2026-12-21: OCI deployment layout](docs/decisions.md#2026-12-21-oci-deployment-layout)
- [2026-12-21: Retention](docs/decisions.md#2026-12-21-retention)
- [2026-12-22: Columnar format (.tvc), Phase 3](docs/decisions.md#2026-12-22-columnar-format-tvc-phase-3)
- [2026-12-22: Columnar format v2, Phase 3b (snapshot diffs, stream body, parallel decode)](docs/decisions.md#2026-12-22-columnar-format-v2-phase-3b-snapshot-diffs-stream-body-parallel-decode)
- [2026-12-23: Python bindings, MCP server and agent eval, Phase 4](docs/decisions.md#2026-12-23-python-bindings-mcp-server-and-agent-eval-phase-4)

Security policy, what is fuzzed, and the audit done before publishing: [SECURITY.md](SECURITY.md).

## Build

You need GCC 13+, Clang 17+ or Apple Clang 16+, plus CMake 3.25+, Ninja and vcpkg (`VCPKG_ROOT`, default `~/vcpkg`).

```sh
make build     # debug build (vcpkg installs dependencies on first configure)
make test      # unit and property tests
make asan      # tests under AddressSanitizer
make ubsan     # tests under UndefinedBehaviorSanitizer
make tidy      # clang-tidy (warnings are errors)
make lint      # clang-format check (pinned 23.1.8 via uvx)
make fuzz-run  # libFuzzer: codec, segment reader, .tvc reader, int columns (FUZZ_SECONDS=60 each)
make python-test mcp-test   # pytest for the bindings and the MCP server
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

Later (2026-12-23): folding the replay into the diff merge took full-depth Coinbase BTC `book_at` to p50 0.61 ms and p99 0.87-0.89 ms on a quiet machine ([details](docs/decisions.md#2026-12-23-book_at-tail-latency-roadmap-item-2)).

Later (2026-12-24, encoding: [details](docs/decisions.md#2026-12-24-encode-speed-roadmap-item-5)): whole-file single-thread scans got 20-33% faster (a group wholly inside the range skips the `recv_ts` column and the per-row filter; the delta-by-side prefix sums keep their running sums in registers). Median of two `make eval` runs, TickVault vs the faster Parquet file: faster on all six feeds, by 1.02-1.45x in the second run. In the first run OKX BTC read 7.0 ms against its 3.7 ms standalone (the machine was busy), so TickVault won 5 of 6 there ([second run](docs/results/format-eval-20261224T150325Z.md), [first run](docs/results/format-eval-20261224T150245Z.md), [details](docs/decisions.md#2026-12-24-single-thread-scans-roadmap-item-4)).

**What still misses:**
- **Size and latency at once on Coinbase BTC.** The default layout keeps full-depth `book_at` near 1 ms, but Coinbase BTC is 22% larger than Parquet. The archive layout is 8% smaller than Parquet, but its full-depth p99 is 2.3 ms. Between the two, latency grows with the number of diffs a query merges. Decoding the keyframe and the diffs in parallel would bring the archive layout's latency down. So would checkpoint diffs against the keyframe every few groups, which would cap how many diffs a query merges.
- **Tried for the size gap and dropped** (2026-12-27/28, [details](docs/decisions.md#2026-12-27-compression-gap-vs-parquet-roadmap-item-83-higher-zstd-level-tried-dropped)): zstd level 19 is 4.7% smaller but 1-10% slower to decode and still 16% above Parquet on Coinbase BTC; a byte-plane layout is 5.2% larger.
- **Coinbase BTC p99 in the default layout** exceeded 1 ms in 1 of 4 runs (1.34 ms). Its p50 is 0.65 ms.
- **Single-thread whole-file scans** now beat DuckDB on all six feeds in the latest run, but the margin on Kraken ETH is only 2% (see "Later" above). The remaining time is zstd decompression (about half). Cutting it means a format change: storing the hot columns uncompressed would grow them by about 40%, and the size goal wins.
- **Encoding** is 3.9-5.6M events/s (Phase 3: 4.5-7.2M). The writer no longer encodes a group's full book when the diff is already smaller than its level count, which lifted Coinbase BTC from 3.0 to 4.6M events/s with byte-identical output. What remains is the adaptive search: each int chunk is encoded with every candidate encoding and compressed, and the smallest is kept.

## Python bindings (Phase 4)

```sh
uv pip install ./bindings/python      # builds the extension (needs vcpkg, as for the C++ build)
make python-test TVC=runs/<run>/tvc   # pytest; TVC adds the checks against tv-col query
```

```python
import tickvault
f = tickvault.open("runs/<run>/tvc/kraken/BTC-USD/2026-12-21/01.tvc")
book = f.book_at("2026-12-21T01:40:00Z", depth=10)  # pyarrow.Table: side, level, price, size
events = f.scan(f.first_ts, f.first_ts + 60 * 10**9)  # recv_ts, exchange_ts, side, price, size, flags
tickvault.format_fixed(book["price"][0].as_py())     # "45923.3": prices are int64 at 1e-8
```

- Tables come through the Arrow C Data Interface (PyCapsules), with no Arrow C++ dependency. `scan` hands the decoder's int64 vectors to Arrow as they are, one record batch per row group, and pytest checks the buffer addresses. `side` and `flags` are unpacked from a byte per row. `book_at` builds its columns once from the reconstructed book.
- `scan(t0, t1)` selects events by time key (running max of `recv_ts`), the same definition `book_at` uses, so each group's slice is contiguous. `tv-col scan` filters on raw `recv_ts`.
- Tables stay valid after the file is closed or deleted.

Runnable examples are in [`examples/python`](examples/python): `book_snapshot.py` prints the book at
a moment with exact fixed-point formatting, and `minute_summary.py` gives per-minute update counts
and the spread from one `scan` plus pyarrow. `TVC=<file.tvc> make examples-test` checks both against
`book_at` and `scan`.

## MCP server (Phase 4)

`apps/tv-mcp` is a stdio MCP server built on the official Python SDK (`mcp` 2.4) and the bindings:

```sh
make mcp-test TVC=runs/<run>/tvc
claude mcp add tickvault -- $PWD/apps/tv-mcp/.venv/bin/tv-mcp --data $PWD/runs/<run>/tvc
```

Tools (typed, structured output; prices and sizes are exact decimal strings; times are ISO-8601 UTC or integer ns):

- `list_feeds_and_time_ranges()`
- `get_book(exchange, symbol, ts, depth=10)`: depth 0 returns every level
- `get_mid_price(exchange, symbol, ts)`: best bid and ask with sizes, mid, spread
- `get_spread_series(exchange, symbol, start, end, step_seconds="60")`: samples plus mean, min and max
- `get_volume_at_levels(exchange, symbol, ts, levels=N | within_bps=B)`

Unknown feeds, times outside the recording and bad arguments come back as tool errors with the reason. Each hour file starts with an empty book, so right after a rotation a query only sees levels the venue has sent since.

`tv-col query {book|mid|spread|volume|feeds}` gives the same answers by replaying every event through `tv::OrderBook`. It doesn't use `book_at`, the bindings or the server, so it serves as ground truth. Comparing the server with it on the recording found an int64 overflow: Coinbase rests asks near 64 million USD, and `price * 2e4` wrapped in Arrow.

### Agent eval (`make mcp-eval`, 2026-12-23)

100 questions about the 30-minute recording, generated from 13 templates with a fixed seed. The templates cover:

- book state at a time: mid, best bid, spread, best-ask size, k-th level price and size
- resting size over the best N levels or within B bps of the mid
- mean and max spread over a sampled window
- mid change between two times
- which exchange had the highest mid
- feed time ranges

Each answer comes from `tv-col query` and is graded automatically. Most must match exactly; a mean spread may differ by up to 1e-4 relative, and a time by up to 1 ms. The agent is Claude Code 2.1.356 headless (`claude -p`), with **claude-sonnet-5-5** in both arms. Both arms get the same prompt, at most 30 turns, a 600 s timeout and no user settings or plugins, and run 4 at a time.

- **mcp:** only the tickvault MCP tools.
- **baseline:** Bash, Read, Grep and Glob in a temporary directory with the .tvc files, README, docs and a `tv-col` limited to scan, info and verify (`query` refused).

| | MCP | Baseline |
|---|---|---|
| Correct | **100/100** | **34/100** (38/100 counting the 5 sandbox-leak runs) |
| Median per question | 3.5 s, 2 turns, 1 tool call | 111 s, 9 turns, 9 tool calls |
| Wall time, 100 questions, 4 at a time | 94 s | 67 min |
| Output tokens | 27,850 | 701,213 |
| CLI list-price estimate (not billed on a subscription) | $1.87 | $18.86 |

The 62 baseline misses break down like this:

- **50 declined** (`unknown`, `unavailable`). The agent wouldn't reverse-engineer the format from the bytes and asked for the headers or for `query`.
- **5 wrong values.** Three `bps_volume` answers are exactly twice the truth (its hand-written decoder double-counted), one mid is off by a tick, and one level size is wrong.
- **4 with no ANSWER line**, mostly a decoder still in progress when turns ran out.
- **3 timeouts.**

When the baseline did decode the format, it took 3-10 minutes per question.

The audit flagged 5 baseline runs that left the sandbox and found the repo in the home directory:

- three read the `tv-format` headers to write a decoder
- one linked the repo's `tv-format` library
- one loaded the built Python bindings
- one only looked around

Four of the five answered correctly. **The baseline result we report is 34/100**, with those runs excluded. The 38/100 that `make mcp-eval` prints as "accuracy" counts them. Always quote the clean number ("correct without audit flags" in the report). The sandbox limits tools, not filesystem reads. The full report with failure examples is `docs/results/mcp-eval-2026-12-23.md`. The 20-question pilot that came first took 19 s (MCP, $0.39) and 22 min (baseline, $4.26).
