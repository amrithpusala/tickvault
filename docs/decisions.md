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
