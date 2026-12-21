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

### 2. Disk budget and retention (proposal, to be decided)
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
