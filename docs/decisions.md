# Decisions

## 2026-12-20: C++23, not C++20
std::expected is a C++23 library feature, and CLAUDE.md requires std::expected for recoverable errors.
CMake sets CMAKE_CXX_STANDARD 23 with CMAKE_CXX_EXTENSIONS OFF and requires GCC 13+ or Clang 17+.
- Mac: Apple clang 21 works.
- CI: ubuntu-latest (24.04) and ubuntu-24.04-arm work with GCC 13 / Clang 18.
- OCI Ampere A1 on Ubuntu 24.04 works with GCC 13.

## 2026-12-20: Add spdlog and toml++
These two weren't on the original library list. They're small and header-friendly, both are in vcpkg,
and they cover the two gaps in Phase 1. spdlog gives async, rate-limitable structured logging without
iostreams on the hot path. toml++ gives a TOML config with clear error messages. Writing either by hand
would be more code to test, with no benefit.

## 2026-12-20: Build for both aarch64 and x86_64 Linux
The primary target, OCI Ampere A1, is aarch64. The E2.1.Micro fallback is AMD x86_64, so a binary for
only one architecture wouldn't run on the fallback. CI builds and tests natively on ubuntu-latest
(x86_64) and ubuntu-24.04-arm (aarch64) instead of cross-compiling. Native runners avoid sysroot and
vcpkg triplet issues and also run the test suite on the real architecture.

## 2026-12-20: Local toolchain via Homebrew and ~/vcpkg
cmake, ninja, llvm (for clang-tidy and clang-format) and pkg-config are installed with Homebrew.
vcpkg is cloned to ~/vcpkg and found through VCPKG_ROOT. Homebrew is the standard way to get these on
macOS and is easy to remove. Keeping vcpkg outside the repo leaves the repo small. The vcpkg.json
manifest pins a baseline, so local and CI resolve the same port versions.

## 2026-12-20: Integrity and pair choices (carried over from the Rust plan)
- OKX deprecated its order book checksum (always 0), so OKX integrity is seqId/prevSeqId continuity.
- OKX global lists no BTC-USD or ETH-USD spot, so the recorder records BTC-USDT and ETH-USDT.
- Kraken is subscribed at depth 100. Its checksum always covers the top 10 levels.
- Coinbase level2 has no checksum, so integrity is sequence_num, counted across the whole connection.
  The docs conflict on whether it's per product, so it gets checked against live data.
- A resync is a reconnect. That gives a clean snapshot and resets Coinbase's per-connection counter.

## Follow-ups for the next session (recorded 2026-12-21)

### 1. Acceptance and soak runs save their metrics
Phase 1's 30-minute acceptance run proved zero checksum failures and zero gaps from a log with no
warnings, but it didn't keep exact counts or peak RSS. From now on, every acceptance or soak run
scrapes `:9100/metrics` every 10 s into `runs/<UTC timestamp>/metrics.csv` (columns: timestamp,
metric, labels, value). The run's log, config and `tv-inspect` output go in the same directory.
A small script or Makefile target (`make soak DURATION=1800`) starts the recorder, the scraper
and the final `tv-inspect`. It prints checksum checks and failures, gaps, resyncs and reconnects
per feed, plus peak RSS against the 1 GB budget.

### 2. Disk budget and retention (decided 2026-12-21: see "Retention" below)
Measured on the 30-minute run (all 6 feeds): raw was 37 MB and events 181 MB, about 10.5 GB/day
in total (raw ~1.8 GB/day, events ~8.7 GB/day). The OCI VM has 200 GB.

The events stream is derived data: replaying the raw frames regenerates it exactly. Raw frames
are the source of truth, and they're already zstd-compressed. Proposal:
- Keep raw frames locally for 30 days (~54 GB), and offload each sealed hour to off-box storage
  (OCI Object Storage or another bucket) by a daily job. Delete locally only after the upload's
  checksum is verified.
- Treat events as cache: keep 7 days locally (~61 GB) and regenerate older days from raw when
  needed. Once Phase 3's columnar format exists, convert sealed days and delete the row-format
  events.
- Cheap win before Phase 3: zstd-compress sealed hourly events segments (likely ~5-10x, to be
  measured). That would cut events to ~1-2 GB/day.
- Daily offload job (systemd timer, 00:30 UTC): for every segment of the previous UTC day, run
  `tv-inspect`, upload, verify the remote size and checksum, write a manifest, then apply
  retention. Alert (Prometheus) when free disk is under 30 GB or an offload fails.
- Steady state: ~54 GB raw + ~61 GB events (or ~10 GB compressed), well within 200 GB with room
  for adding feeds.
Open: which off-box target (OCI Always Free Object Storage is only 20 GB, so long-term raw needs
a paid bucket or another store), and the exact N for each tier.

## 2026-12-21: OCI deployment layout
- Free Tier account, not pay-as-you-go: A1.Flex capped at 2 OCPU / 12 GB, and boot (50 GB) +
  data block volume (140 GB) = 190 GB. The caps are enforced in Terraform variable validation.
- Data lives on a separate block volume (`prevent_destroy`), so replacing the VM keeps recordings.
- Only SSH is open, from one CIDR. Grafana, Prometheus and the recorder's metrics bind to 127.0.0.1;
  Grafana is reached through an SSH tunnel. No TLS or auth proxy to maintain.
- No compiling on the VM. CI builds the release binaries natively on ubuntu-24.04-arm (same
  toolchain and vcpkg cache as the test jobs), runs the release tests, and pushes a small runtime
  image to GHCR tagged `sha-<commit>` and `main`. deploy.sh pulls the tag for the local HEAD.
  This replaces a 30-60 min first build on 2 OCPUs. The image is aarch64 only for now; the
  E2.1.Micro fallback would need an amd64 build added to the same job.
- The recorder and retention run as containers under systemd (`docker run`, not compose), so
  systemd owns restarts, ordering after the data mount, and SIGTERM on stop.
- "Last data written" comes from the newest segment mtime on disk (node_exporter textfile collector),
  not from recorder counters, so it measures what actually reached the disk.

## 2026-12-21: Retention
Decided, replacing the proposal in follow-up 2:
- Raw frames: keep 30 days (day directories dated on or after today minus 30, UTC).
- Events: zstd-compress every sealed hourly segment to `<HH>.seg.zst`, and keep 7 days. Older events
  are regenerated from raw when needed.
- One daily job, `tv-retention` (systemd timer at 00:30 UTC, `Persistent=true` so a run missed while
  the VM was stopped happens on the next boot). Nothing is deleted unless tv-inspect verified it in
  that run: an events `.seg` is removed only after tv-inspect passes and its `.zst` decompresses
  byte-identical; an expired file is inspected (a `.zst` is decompressed first) before deletion. A
  file that fails is kept and counted in `tickvault_retention_failed_files`, which Grafana shows.
  A human decides what to do with it.

Measured on a 5-minute live run (2026-12-22, all six feeds): events compress 3.9x at zstd 3,
4.2x at 9 and 4.6x at 19. Level 19 was 18x slower than 9 for 10% more, so the job uses 9.

Disk estimate for the 140 GB data volume (ext4 with a 1% root reserve), using the 30-minute
Phase 1 rates (raw 1.8 GB/day, events 8.7 GB/day uncompressed, 2.1 GB/day at 4.2x). The daily
peak is just before the 00:30 run:
- raw, 31 date directories: ~57 GB
- events, yesterday plus 30 min still uncompressed: ~9 GB
- events, 7 compressed days: ~15 GB
- total ~81 GB, leaving ~55 GB free. The disk doesn't fill at steady state.
If retention stops running, the volume fills in about 5 days at 10.5 GB/day. Grafana's "Data
volume free" turns orange under 40 GB and red under 25 GB (about 2 days left), and "Retention:
last success" turns orange after 26 h. Off-box archiving of raw beyond 30 days is still open.

## 2026-12-22: Columnar format (.tvc), Phase 3
- One file per feed and hour, mirroring the events segments. Row groups hold one zstd chunk per
  column. Integer chunks try several encodings and keep the smallest after zstd, recording the
  choice in the chunk, so readers need no configuration. Measured on the 30-minute run: delta won
  every timestamp chunk (delta-of-delta never did: events of one message share a timestamp),
  delta-by-side won every price chunk, and plain zigzag won every size chunk.
- 4096-row groups, not 64k. With 64k-row groups book_at p99 was 4-8 ms: decoding a group alone
  took ~1 ms. With 4096 rows the group path takes 150-220 µs at p50.
- Snapshots keep the best 512 levels per side, with a full keyframe every 65,536 rows. Full
  snapshots in every 4096-row group made Coinbase files 6-7x larger (37k levels each). OKX's
  books are 400 per side, so 512 makes every OKX group a keyframe. With 256, 95% of OKX
  full-depth queries took the keyframe path (p99 5.6 ms).
- book_at is defined on the running max of recv_ts (a wall clock that can step back), so time
  keys never decrease within a file.
- FlatBook (sorted vectors, best level last) replaces std::map for reconstruction, and replay
  uses one sort plus one merge per run of events. Per-event inserts were quadratic on Coinbase
  snapshots, which arrive best first (p99 87 ms).
- Kraken display precision isn't in the event stream. `tv-col verify` takes it as a flag, and
  `make eval` passes the documented live values.
- Open: Coinbase full-depth book_at (p99 ~5 ms) and long-range scans (DuckDB 1.6-6.7x faster)
  miss. README "Columnar format" lists what would close each gap.

## 2026-12-22: Columnar format v2, Phase 3b (snapshot diffs, stream body, parallel decode)
Measured on the 30-minute recording (3,185,578 events) on the same laptop as Phase 3.
- Snapshots are diffs between full keyframes (format v2). Each group stores the levels the
  previous group changed, at their new sizes, instead of a top-512 snapshot. A full book is
  stored when it isn't larger than the diff, after a snapshot message, and every keyframe_rows
  rows. Full-depth Coinbase BTC book_at p99 fell from 4.6-5.4 ms to 0.90-1.34 ms (four runs).
  The size win comes from spacing keyframes further apart, not from diffs alone. Each 37k-level
  Coinbase BTC keyframe is about 200 KB, so at 65,536 rows Coinbase BTC only went from 7.29 to
  7.10 bytes/event (Parquet: 5.80).
- keyframe_rows trades Coinbase size against full-depth latency. Coinbase BTC, same build:
  65,536: 7.10 B/ev, p99 0.89 ms; 131,072: 5.85, 1.38 ms; 262,144: 5.35, 2.4 ms. The default
  stays 65,536 for the <1 ms goal. 262,144 is the archive setting (eval's tvc_archive), and the
  only one that beats Parquet on Coinbase BTC. Kraken stores full books in every group (200
  levels, never larger than a diff), so its size and latency don't depend on keyframe_rows.
- The top-of-book fast path is gone: with diffs, every depth takes the same path. Coinbase
  top-10/100 p99 went from 0.52-0.79 ms to 0.58-0.95 ms (median of four runs).
- Diff merging is branchless (pairwise merges of the diffs, then one merge into the book). The
  compare-and-branch version spent about 1.4x as long merging on Coinbase BTC: 353 µs p50
  against 250 µs for the branchless one. Rewriting it to reuse its buffers made no difference.
- Int columns use a stream body (bit 6 of the encoding byte): a byte-length nibble per value,
  then the bytes. On whole-file scans it was about 35% faster than LEB128 varints, for +3.3%
  bytes. Bit-packed blocks of 128 (DELTA_BINARY_PACKED style, tried and removed) were about as
  fast but +19% bytes, or +13% with byte-aligned widths; block size 32/64/128 changed size by
  under 1%. One width per block pays for the block's largest value, and varints don't.
  Choosing the smaller of varint and stream per chunk picked varints almost everywhere, saving
  0.7% and losing the speed, so the writer uses stream unless told otherwise (`--body`).
- Snapshots use the stream body too: decoding a 37k-level keyframe went from about 500 µs to
  270 µs.
- The varint decoder stays one fused loop. Splitting decoding from the inverse transform,
  needed for the stream body, made varint scans 10-15% slower.
- Scans decode row groups on several threads (GroupDecoder: a decompressor and buffers per
  thread, sharing the file descriptor and footer). Whole-file scans on every CPU went from
  losing to DuckDB by 3.8-6.7x to winning by 1.2-2.5x. On one thread DuckDB still wins 5 of 6
  feeds, by up to 1.5x. A profile shows zstd at about half of the remaining time; README lists
  the next steps.
- The writer is about 25% slower (3.4-5.7M events/s), because it encodes every group's full
  book to compare its size with the diff. That's an open item.

## 2026-12-23: Python bindings, MCP server and agent eval, Phase 4
- Bindings use pybind11 and export Arrow through the C Data Interface (PyCapsules) instead of
  linking Arrow C++, so the wheel needs no Arrow build and pyarrow (or any Arrow consumer)
  imports the decoder's buffers without a copy. They build with scikit-build-core.
- The bindings have their own vcpkg manifest (zstd, zlib, crc32c, same baseline) and install
  tree in their build directory. Sharing the repo's `vcpkg_installed` let a wheel build that
  saw another compiler (Homebrew LLVM on PATH) start rebuilding every package of the main build.
- `scan(t0, t1)` filters on the time key (running max of recv_ts), as `book_at` does, so each
  group's slice is contiguous and zero-copy. It differs from `tv-col scan` (raw recv_ts) when
  the clock steps back.
- Ground truth for the eval is `tv-col query`, a full replay through `tv::OrderBook`, not
  `book_at`, so the eval also checks the snapshot path. A property test ties the two together.
  The real-data comparison found an int64 overflow in the MCP server's bps band (Coinbase asks
  near 64M USD times 2e4); bounds are now divided out in Python ints.
- MCP server: official Python SDK 2.4 (`MCPServer`), stdio, typed Pydantic outputs, prices as
  exact decimal strings. Expected errors are `ToolError`s so the model sees the reason; other
  exceptions stay generic.
- Eval: claude -p with claude-sonnet-5-5 in both arms (cheaper on subscription quota than Opus;
  the question is the tools, not the model). Same prompt, 30 turns, 600 s. The baseline gets
  Bash and a tv-col wrapper without `query`. Results: MCP 100/100, baseline 34/100 as reported (38 counting
  runs that read the repo outside the sandbox). After the pilot, the prompt says the run is
  unattended, because the baseline stopped to ask for permission that can't be given headless.
- Open: the baseline sandbox doesn't stop filesystem reads (5 of 100 runs found the repo). A
  stricter run would use Claude Code's sandbox settings or a container with only the data.

## 2026-12-23: Fuzzing with libFuzzer, Phase 5
- Targets: the event codec, the segment reader, the `.tvc` reader (footer, chunks, snapshot
  chain, `book_at`) and the int column decoder, built with ASan and UBSan. Each checks a
  property, not just survival: accepted codec input re-encodes to the same bytes, segment
  byte accounting adds up, books stay sorted, and columns round-trip.
- A standalone CMake project (`fuzz/`) with its own vcpkg manifest, for the same reason as
  the bindings: a compiler change must not rebuild the main build's packages.
- CI fuzzes with clang 20 from Ubuntu 24.04's updates. Clang 18 can't compile `std::expected`
  against libstdc++ 13, because libstdc++ only enables `<expected>` when `__cpp_concepts` is
  at least 202002L, which clang reaches in version 19. So the "Clang 17+" floor in CLAUDE.md
  holds only with libc++. With libstdc++ (GCC 13's, as on Ubuntu 24.04), Clang 19+ is needed.
  The main build uses GCC 13, so this matters only for clang builds on Linux.
- On macOS the fuzz build links with `/usr/bin/ld`. An older ld earlier on PATH (Anaconda's
  cctools) asserts on LLVM 2x objects.

## 2026-12-23: Azure for Students fallback (infra/azure)
OCI had no A1 capacity for over a day, so `infra/azure/` is a fallback that can be applied
instead. It's a bridge of about 3.5 months, not a free home. Full steps are in
`docs/deploy-azure.md`.
- Size: `Standard_B1ms` (x86_64, 1 vCPU, 2 GiB), $15.11/month in East US, the cheapest size
  with 2+ GB. ARM isn't cheaper on Azure (B2pls_v2 is $24.53). The free 12-month sizes all have
  1 GiB, below the 1 GB recorder cap plus monitoring.
- Disks: a 128 GB Standard HDD data disk (S10, $5.89) instead of 150 GB, because 150 GB bills
  at the 256 GB tier (S15, $11.33) and retention peaks around 81 GB. The OS disk is 32 GB
  Standard HDD (S4, $1.54). The variables only allow these tiers.
- Total about $28/month including a ~$3.65 Standard static IP and ~$2 of HDD transactions
  (an estimate, to be checked in Cost analysis), so $100 lasts about 3.5 months. The Students
  subscription is disabled when the credit runs out, so it can't bill. A subscription budget
  ($28) emails at 50/80/100% of actual spend and at a 100% forecast. Microsoft's docs disagree on
  whether budgets work on this offer, so `create_budget` can turn it off.
- Reuse: the OCI cloud-init is read from `infra/terraform/` and one detail is swapped with
  `replace()`, the wait for the data disk (`/dev/disk/azure/data/by-lun/0` or
  `/dev/disk/azure/scsi1/lun0` instead of `/dev/oracleoci/oraclevdb`). A precondition fails the
  plan if the OCI file changes so the swap no longer matches. The admin user is `ubuntu` as on
  OCI, so deploy.sh, remote-install.sh, the systemd units, retention and compose are unchanged.
- CI images are multi-arch from now on, replacing "aarch64 only for now" above. Each
  architecture builds and tests natively (ubuntu-24.04-arm, ubuntu-24.04), pushes by digest, and
  a merge job tags one manifest list `sha-<commit>` and `main`. deploy.sh pulls the same tag on
  OCI and Azure.
- Network: an NSG with a single inbound rule, TCP 22 from `ssh_ingress_cidr`, on both the subnet
  and the NIC. Standard public IPs are closed unless an NSG allows traffic.
- Applied 2026-12-23 in `denmarkeast`. The Students subscription has an "Allowed resource
  deployment regions" policy: only germanywestcentral, austriaeast, chilecentral, denmarkeast
  and westus3, and `az vm list-skus` shows B1ms offered only in denmarkeast (the others list
  only v2 B sizes). Azure's public price list has no B1ms price for denmarkeast, so the
  ~$28/month estimate is unconfirmed (nearby regions list B1ms at $0.024/h, about $31/month
  in total, 3.2 months). Confirmed on the VM: image `Canonical:ubuntu-24_04-lts:server`,
  the disk at `/dev/disk/azure/data/by-lun/0`, and the Students offer accepted the budget.

## ROADMAP
Remaining work, in order. Each item gets its own branch and PR, which merges once CI passes.
Items marked **(needs owner)** cost money, create or change cloud resources, or make the repo
public, so they wait for the owner's go-ahead.

1. ~~Phase 5 polish: README, libFuzzer targets, security pass~~ (PR #4)
2. ~~`book_at` p99 under 1 ms~~ Done as far as it goes (PR #8): p99 is 0.23-0.89 ms on every feed
   on a quiet machine, but Coinbase BTC-USD can still pass 1 ms when the machine is busy.
   Further gains need a faster keyframe decode (zstd plus varint decode, about 45% of a
   37k-level query), which means a format change: see item 4.
3. **`make soak`** (follow-up 1, 2026-12-21). Script and target are written (`infra/scripts/soak.sh`); what's left is the 30-min local run and its committed report. Starts the recorder for DURATION, scrapes
   `:9100/metrics` every 10 s into `runs/<ts>/metrics.csv`, then runs tv-inspect. It prints
   checksum checks and failures, gaps, resyncs and reconnects per feed, plus peak RSS against
   the 1 GB budget. Run once locally (30 min) and commit the report.
4. ~~Single-thread whole-file scans~~ Done (PR #10): faster than DuckDB's Parquet on all six feeds
   in the latest `make eval`, by 1.02-1.45x. What's left is zstd decompression (about half the
   time), which needs a format change that conflicts with the size goal.
5. ~~Encoding speed~~ Done (PR #11): Coinbase BTC 3.0 -> 4.6M events/s, output byte-identical.
   The rest is the adaptive per-chunk search, which is what keeps the files small.
6. **(needs owner)** Deploy with `infra/` (terraform apply, deploy.sh), then a 24 h soak on the
   VM with `make soak`. Use OCI (`infra/terraform`) when A1 capacity is back, or the Azure for
   Students fallback (`infra/azure`, `docs/deploy-azure.md`, about $28/month, ~3.5 months).
7. ~~Make the repository public~~ Done (2026-12-24). The owner chose not to rewrite history, so
   the commit author email stays. Before the switch: gitleaks over all 135 commits found nothing,
   and no tfvars, state, key or `.oci` file is tracked (only `*.tfvars.example`). CI ran green
   on main afterwards. Earlier push runs had failed to start on the private repo's billing limit.
8. Recording backlog (owner, 2026-12-24), recording until 2027-01-22:
   1. ~~Rolling local copy and stats~~ `sync-from-vm.sh` (daily launchd job) and `tv-stats.py`
      (PRs #14, #17).
   2. ~~Exporter to Counterflow's format~~ No converter needed: Counterflow reads the synced
      events segments directly.
   3. ~~Compression gap vs Parquet~~ Nothing kept: zstd level 9/19 (4.7% smaller, slower decode)
      and a byte-plane layout (5.2% larger) both failed their benchmarks. Coinbase BTC stays 22%
      larger than Parquet in the default layout; the archive layout (262,144-row keyframes) is the
      one that beats it (PRs #19, #20).
   4. ~~README results from the soak, plus a Grafana screenshot~~ (PR #18).
   5. ~~Python examples~~ `examples/python` (PR #21). A notebook was not added.
   What is left is the recording itself: daily health check to 2027-01-22, then a final sync and
   `tv-stats.py` run, and the owner decides on teardown.
9. **After 2027-01-22 only (owner, 2027-01-01):** make the recorder write a snapshot at each
   hour-file rollover, so every events file can be verified on its own. Today a new hour file
   starts mid-stream, so `tv-col verify` on one file flags the Kraken CRC and the OKX
   seqId/prevSeqId chain until the next snapshot. The recorder and the VM stay unchanged until
   the recording window ends; until then verification chains state across hour files instead.

## 2027-01-02: verify across hour files
The first multi-day eval (Dec 30, one day of all six feeds) failed at `tv-col verify`: every Kraken
and OKX hour file had bad CRCs or links. The cause is the file boundary, not the data: the recorder
rolls to a new hour file without writing a snapshot (ROADMAP item 9 changes that after Jan 22), so
a replay that starts at the top of a file starts from an empty book. Kraken's CRC is wrong until
the top 10 levels have filled (about 2 minutes); OKX's link chain has no start until a reconnect.
`tv-col verify --chain` carries the book and link state across a feed's files in time order. Checks
in the first 10 minutes of a chain with no snapshot are counted as `crc_warmup` (and the first OKX
link as `links_warmup`), not as failures. On three consecutive hours of Kraken BTC and OKX BTC: per
file 7,893 bad CRCs and 77,496 bad links; chained 0 bad, 4,452 warm-up CRCs. `book_at` probes are
unchanged and still check each file against its own replay. The cost: a real CRC failure in the
first 10 minutes of a chain is not reported.
$a
Re-measured full-depth `book_at` on the 30-minute recording (5000 random timestamps per run):
- **The earlier 1.34 ms was mostly the machine.** The six runs before this change had a Coinbase
  BTC-USD p99 of 0.91-1.78 ms with the load average near 4 (a browser and other work running);
  the same code on a quiet machine gave 0.93, 0.94 and 0.93 ms. Judge p99 on a quiet machine.
- **Tried and dropped:** reusing the snapshot decoder's two level buffers across calls. No
  change (p99 0.92 vs 0.93 ms): the allocator already reuses those blocks.
- **Kept:** a query rewrote the whole book three times: the keyframe decode, the diff merge, and
  the replay of the group's events up to t. The replay is now collapsed into one more diff and
  merged with the rest, so it's two. Coinbase BTC-USD p50 0.67 -> 0.61 ms, p99 0.93 -> 0.88 ms
  (three runs: 0.89, 0.87, 0.88). Other feeds, p99: Coinbase ETH 0.58-0.70, Kraken 0.23-0.37,
  OKX 0.34-0.38 ms. A property test checks the merged path against replaying the events one by one.
- **What remains:** keyframe decode is 276 us of the 610 us median on a 37.5k-level book, mostly
  zstd and varint decode. Checkpointing diffs would not help: a query merges about 7 diffs, 118 us.

## 2026-12-24: Single-thread scans, ROADMAP item 4
Whole-file scan, 1 thread, median of 30 on the 30-minute recording (Coinbase BTC / ETH, Kraken
BTC / ETH, OKX BTC / ETH, ms):
- before: 7.27 / 7.08 / 9.23 / 7.01 / 5.53 / 3.54
- skip `recv_ts` and the per-row filter for groups wholly inside the range: 5.28 / 5.61 / 7.18 /
  5.45 / 4.02 / 2.59. The footer's min/max prove which groups need no filter; only the groups
  straddling t0 or t1 decode `recv_ts`.
- delta-by-side prefix sums with both running sums in registers instead of a two-element array
  (each row waited on the previous store): 5.17 / 4.72 / 6.18 / 4.65 / 3.58 / 2.32.
Results are identical to the old binary on 42 checks (6 feeds x 7 ranges: whole file, minutes,
straddling, empty), and `tv-col verify` still passes (681,444 Kraken CRC32 ok, 0 bad).

`make eval` against DuckDB (whole file, 1 thread, TickVault vs the faster Parquet file): in the
second run, faster on all six feeds, by 1.45x (Coinbase BTC), 1.04x, 1.09x, 1.02x (Kraken ETH,
noise-level), 1.36x, 1.22x. In the first run, 5 of 6: OKX BTC read 7.0 ms there against 3.7 ms
standalone, with the load average near 3.6. Both reports are in `docs/results/`.

Not done: lighter compression of the hot columns. Stored sizes versus raw are 0.68-0.71 for the
recv_ts, price and size chunks, so storing them uncompressed would grow the file about 40%,
against the goal of being smaller than Parquet. The scan is now mostly zstd.

## 2026-12-24: Encode speed, ROADMAP item 5
`Writer::start_group` encoded a full snapshot of the book for every group only to compare its
size with the diff. A full snapshot takes at least a byte per level (two columns, each value at
least half a byte), so when the diff is smaller than the level count the full book can't win and
isn't encoded. The decision rule is unchanged, so the output is too: the converted files are
byte-identical (sha256) to the old writer's for all six feeds in the default and archive layouts
(19,089,830 and 17,499,148 bytes). A property test checks the bound on every keyframe.

Encode throughput, benchmark median of 7, two rounds averaged, M events/s, before -> after:
Coinbase BTC 3.00 -> 4.58, Coinbase ETH 4.10 -> 4.98, Kraken BTC 3.70 -> 4.11, Kraken ETH
3.64 -> 3.92, OKX BTC 5.17 -> 5.59, OKX ETH 4.92 -> 5.31. The gain follows book size: the 37.5k-
level Coinbase book was the expensive one to encode every group.

Not done: the rest of the gap to Phase 3 (4.5-7.2M) is the adaptive search that tries each
candidate encoding on every int chunk and zstd-compresses each. It is what gets the files below
Parquet's size, so it stays.

## 2026-12-25: Syncing recordings to the Mac
`infra/scripts/sync-from-vm.sh` (launchd plist in `infra/launchd/`, not loaded for the owner):
- **Events, not raw.** Counterflow's loader globs `<data_dir>/events/<exchange>/<symbol>/*/*.seg`
  and never reads `raw/`. So the sync is the export: same layout, no converter (backlog item 2).
- **Compressed and left compressed.** Only `.seg.zst`, never decompressed on the Mac (about 2 GB a
  day against 9 GB). Counterflow is adding `.seg.zst` reading itself; `tv-inspect` still reads only
  plain `.seg`. The VM compresses a day after it ends, so the current UTC day is not synced.
- **Rolling 7-day window** (about 14 GB). Older local day directories are deleted, only under
  `~/tickvault-data/events`.
- **20 GB free-space floor.** The needed bytes come from the remote `find` sizes, minus what is
  already local; the run refuses if free space minus that would be under 20 GB.
- **Egress.** A monthly counter in `~/tickvault-data/.sync-state` stops at 80 GB, under Azure's
  100 GB free. Read-only on the VM: nothing is written, deleted or restarted there.
- The VM address is read from `~/.config/tickvault/sync.env` so it stays out of this public repo.

## 2026-12-25: The image package is public, so deploys need no token
`ghcr.io/amrithpusala/tickvault` was made public (anonymous pull of `main` returns both the arm64
and amd64 manifests). `deploy.sh` no longer needs `GHCR_TOKEN`; it still logs in on the VM when
the variable is set, for a private fork. The earlier read-only token was revoked, and the stale
`docker login` on the Azure VM was removed with `docker logout ghcr.io` (nothing else changed there).

## 2026-12-27: Compression gap vs Parquet, ROADMAP item 8.3 (higher zstd level: tried, dropped)
The gap is Coinbase BTC-USD in the default layout: 7.10 bytes/event against Parquet's 5.80. Eleven
full keyframes of about 200 KB each are about half of that file; the events alone would be 4.07.
First candidate: a higher zstd level in the writer (`tv-col convert --level`, default 3), since
decoding does not depend on the level. Same 30-minute recording, same build:

| level | all feeds, bytes | Coinbase BTC B/event | convert time |
|---|---:|---:|---:|
| 3 (default) | 19,089,830 | 7.10 | 2.7 s |
| 9 | 18,765,115 (-1.7%) | 6.99 | 3.7 s |
| 19 | 18,196,200 (-4.7%) | 6.72 | 8.6 s |

Decode cost, benchmark median of 5, two interleaved rounds, level 19 over level 3: `decode_all`
0.99-1.05x (slower on five of six feeds), full-depth `book_at` p50 1.01-1.10x. Coinbase BTC went
from 612 to 676 us, which would put its p99 (0.87-0.89 ms today) over the 1 ms goal.

**Dropped.** Level 19 is 4.7% smaller but still 16% larger than Parquet on Coinbase BTC, and it
slows every read path, including the one that has no headroom. Level 3 stays the default.
Convert times are `time` on the whole recording (the first version of this table had them
before they were measured; corrected).

**Byte-plane layout (2026-12-28), dropped.** Idea: the keyframe size column is mostly 4-5 bytes
of near-random digits per level, so store byte 0 of every value, then byte 1, and so on, instead
of value by value, which can help zstd. Tried in the stream body (control nibbles unchanged, bytes
transposed into planes, decoder to match; round trip verified by `tv-col convert`), applied to
every stream-coded int column and the snapshots, as a throwaway patch that is not committed:
all feeds 20,087,459 bytes against 19,089,830 (+5.2%), Coinbase BTC 7.29 against 7.10 bytes/event.
Larger, so no decode benchmark was needed. The value-by-value layout stays.
Not tried: planes for the snapshot size column alone, or a different transform of the sizes
(the other big lever is the 22% of Coinbase BTC that is keyframes, so the archive layout's
262,144-row keyframes remain the only setting that beats Parquet there).
