# TickVault

Rust engine that records live L2 order book feeds from crypto exchanges, stores them in a
custom compressed columnar format, and reconstructs exact book state at any historical timestamp.

## Goals (measurable, every number must be reproducible via `make bench` / `make eval`)
- Record Kraken, OKX, Coinbase L2 feeds 24/7 on Oracle Cloud (OCI) with gap detection and resync
- Verify reconstructed books against exchange CRC32 checksums (Kraken): target 0 failures.
  OKX deprecated its checksum (fixed at 0); OKX and Coinbase integrity is sequence continuity
  (OKX seqId/prevSeqId, Coinbase sequence_num). See docs/feeds.md
- Columnar format (delta-of-delta timestamps, XOR/delta prices and sizes) smaller than Parquet+zstd
- Book reconstruction at any timestamp in <1 ms p99 via snapshots + delta replay
- Python bindings (PyO3, zero-copy Arrow) and an MCP server for AI agents

## Deployment
- Target: Oracle Cloud (OCI) Always Free, Ampere A1 (aarch64). Must build for aarch64-unknown-linux-gnu
- Recorder memory footprint must stay under 1 GB (fits the E2.1.Micro fallback)
- Monitoring: self-hosted Prometheus + Grafana in Docker on the same VM

## Workspace layout
- crates/tv-core      shared types (BookEvent, Side, Price/Size as fixed-point integers)
- crates/tv-recorder  websocket ingestion, normalization, segment writer
- crates/tv-book      order book state, checksum verification
- crates/tv-format    columnar encoder/decoder (later phase)
- crates/tv-py        Python bindings (later phase)
- crates/tv-mcp       MCP server (later phase)
- infra/              Terraform for Oracle Cloud (OCI)

## Engineering standards
- Prices and sizes are fixed-point integers, never f64
- No unwrap()/expect() outside tests; use thiserror in libraries, anyhow in binaries
- Every module has unit tests; parsers and decoders get property tests (proptest)
- cargo fmt, cargo clippy -D warnings, and tests must pass in CI before merge
- Always check the exchange's CURRENT official API docs before writing feed code. Do not rely on memory.
- Small commits, one logical change each, with clear messages
