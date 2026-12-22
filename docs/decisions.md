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
