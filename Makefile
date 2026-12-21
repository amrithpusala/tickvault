.PHONY: fmt lint test check run release aarch64 bench eval

fmt:
	cargo fmt --all

lint:
	cargo fmt --all --check
	cargo clippy --workspace --all-targets -- -D warnings

test:
	cargo test --workspace

check: lint test

run:
	cargo run -p tv-recorder

release:
	cargo build --release -p tv-recorder

# Cross build for OCI Ampere A1. Needs an aarch64 linker, e.g. `cargo install cross`
# then `cross build --release --target aarch64-unknown-linux-gnu -p tv-recorder`.
# CI builds natively on an ubuntu-24.04-arm runner.
aarch64:
	cross build --release --target aarch64-unknown-linux-gnu -p tv-recorder

bench:
	@echo "bench: lands with tv-format (Phase 2)"

eval:
	@echo "eval: lands with tv-format (Phase 2)"
