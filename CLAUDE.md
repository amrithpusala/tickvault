# TickVault

C++23 engine that records live L2 order book feeds from crypto exchanges, stores them in a
custom compressed columnar format, and reconstructs exact book state at any historical timestamp.

## Goals (measurable, every number must be reproducible via `make bench` / `make eval`)
- Record Kraken, OKX, Coinbase L2 feeds 24/7 on Oracle Cloud (OCI) with gap detection and resync
- Verify reconstructed books against exchange CRC32 checksums (Kraken): target 0 failures.
  OKX deprecated its checksum (fixed at 0); OKX and Coinbase integrity is sequence continuity
  (OKX seqId/prevSeqId, Coinbase sequence_num). See docs/feeds.md
- Columnar format (delta-of-delta timestamps, XOR/delta prices and sizes) smaller than Parquet+zstd
- Book reconstruction at any timestamp in <1 ms p99 via snapshots + delta replay
- Python bindings (pybind11, zero-copy Arrow) and an MCP server for AI agents

## Toolchain
- Language: C++23 (CMAKE_CXX_STANDARD 23, no extensions; GCC 13+ or Clang 17+), built with CMake + Ninja (CMakePresets.json), dependencies via vcpkg manifest mode
- Libraries: Boost.Beast + Boost.Asio (websockets, TLS via OpenSSL), simdjson (parsing), zstd,
  prometheus-cpp (metrics), spdlog (logging), toml++ (config), GoogleTest + RapidCheck (tests),
  Google Benchmark (benchmarks)

## Deployment
- Target: Oracle Cloud (OCI) Always Free, Ampere A1 (aarch64, Ubuntu 24.04). Must also build for
  x86_64 Linux (the E2.1.Micro fallback is AMD)
- Recorder memory footprint must stay under 1 GB (fits the E2.1.Micro fallback)
- Monitoring: self-hosted Prometheus + Grafana in Docker on the same VM

## Layout
- libs/tv-core      shared types (BookEvent, Side, Price/Size as fixed-point integers), codec
- libs/tv-book      order book state, checksum verification, sequence tracking
- apps/tv-recorder  websocket ingestion, normalization, segment writer
- libs/tv-format    columnar .tvc format: codecs, writer/reader, book_at reconstruction
- apps/tv-col       convert, verify, scan, export and inspect .tvc files
- eval/             make eval: Parquet+zstd and DuckDB comparison (uv script)
- bindings/python   pybind11 bindings (later phase)
- apps/tv-mcp       MCP server (later phase)
- infra/            Terraform for Oracle Cloud (OCI)

## Engineering standards
- Prices and sizes are fixed-point integers, never double/float
- Recoverable errors use std::expected; no exceptions on the hot path (parse, book update,
  encode, write). Exceptions only at startup/config boundaries, caught before the event loop
- Every module has unit tests (GoogleTest); parsers and decoders get property tests (RapidCheck)
- CI: clang-format and clang-tidy must pass; tests run in normal, ASan and UBSan builds
- Warnings are errors (-Wall -Wextra -Wpedantic -Werror)
- Always check the exchange's CURRENT official API docs before writing feed code. Do not rely on memory.
- Small commits, one logical change each, with clear messages
