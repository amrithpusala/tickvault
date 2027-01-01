# Thin wrappers over CMake presets. Needs VCPKG_ROOT (e.g. ~/vcpkg).
export VCPKG_ROOT ?= $(HOME)/vcpkg
CLANG_FORMAT ?= uvx clang-format@23.1.8
SOURCES := $(shell git ls-files --cached --others --exclude-standard '*.cpp' '*.hpp')

.PHONY: build release test asan ubsan tidy format lint run clean bench eval check-data soak soak-test sync-test stats-test scale-bench examples-test \
        python-test mcp-test mcp-eval fuzz fuzz-run

build:
	cmake --preset debug && cmake --build --preset debug

release:
	cmake --preset release && cmake --build --preset release

test: build
	ctest --preset debug

asan:
	cmake --preset asan && cmake --build --preset asan && ctest --preset asan

ubsan:
	cmake --preset ubsan && cmake --build --preset ubsan && ctest --preset ubsan

tidy:
	cmake --preset tidy && cmake --build --preset tidy

format:
	$(CLANG_FORMAT) -i $(SOURCES)

lint:
	$(CLANG_FORMAT) --dry-run --Werror $(SOURCES)

run: release
	./build/release/apps/tv-recorder/tv-recorder

clean:
	rm -rf build

# Recorder data directory (with an events/ tree) for bench and eval. Results go to runs/<UTC time>.
DATA ?= $(HOME)/tickvault/data
RUN_DIR := runs/$(shell date -u +%Y%m%dT%H%M%SZ)
# Kraken display precision from its instrument channel (docs/feeds.md), for checksum verification.
KRAKEN_PRECISION ?= BTC/USD=1:8 ETH/USD=2:8

# Soak run: start a local recorder for DURATION seconds, scrape :9100/metrics every 10 s into
# runs/<UTC>/metrics.csv, verify sealed segments with tv-inspect and print the per-feed summary.
DURATION ?= 1800
soak: release
	TV_SOAK_START=1 TV_INSPECT=./build/release/apps/tv-recorder/tv-inspect infra/scripts/soak.sh $(DURATION)

soak-test:
	infra/scripts/test-soak.sh

sync-test:
	infra/scripts/test-sync.sh

stats-test:
	infra/scripts/test-stats.sh

# Decompress 2 synced days into a scratch dir, run eval and bench on them, delete the scratch dir.
# Use ARGS=--dry-run to print the space estimate only.
scale-bench:
	infra/scripts/scale-bench.sh $(ARGS)

# TVC=<a .tvc file>; needs the bindings installed in bindings/python/.venv (make python-test).
examples-test:
	bindings/python/.venv/bin/python -m pytest -q examples/python

check-data:
	@test -d "$(DATA)/events" || { echo "no $(DATA)/events: run with DATA=<recorder data dir>"; exit 1; }

bench: release check-data
	./build/release/apps/tv-col/tv-col convert --out $(RUN_DIR)/tvc $(DATA)/events
	TV_BENCH_DATA=$(RUN_DIR)/tvc ./build/release/libs/tv-format/tv_format_bench \
	  --benchmark_out=$(RUN_DIR)/bench.json --benchmark_out_format=json
	# Full-depth book_at on the archive layout (fewer full books; eval.py's tvc_archive).
	./build/release/apps/tv-col/tv-col convert --keyframe-rows 262144 --out $(RUN_DIR)/tvc_archive $(DATA)/events
	TV_BENCH_DATA=$(RUN_DIR)/tvc_archive ./build/release/libs/tv-format/tv_format_bench \
	  --benchmark_filter='^book_at/full/' \
	  --benchmark_out=$(RUN_DIR)/bench_archive.json --benchmark_out_format=json
	@echo "bench: results in $(RUN_DIR)"

eval: release check-data
	uv run --script eval/eval.py --data $(DATA) --tv-col build/release/apps/tv-col/tv-col \
	  --out $(RUN_DIR)/eval $(foreach p,$(KRAKEN_PRECISION),--kraken-precision $(p))
	@echo "eval: results in $(RUN_DIR)/eval"

# Python bindings and the MCP server. Their real-data tests run when TVC is a directory of .tvc
# files (e.g. a bench or mcp-eval run's tvc/); otherwise they are skipped.
TVC ?=
TV_COL := $(CURDIR)/build/release/apps/tv-col/tv-col
PY_TEST_ENV = TV_COL=$(TV_COL) $(if $(TVC),TV_TVC_DIR=$(abspath $(TVC)))

python-test: release
	cd bindings/python && uv venv -q --allow-existing .venv && \
	  uv pip install -q -p .venv/bin/python . pytest && $(PY_TEST_ENV) .venv/bin/python -m pytest -q

mcp-test: release
	cd apps/tv-mcp && uv sync -q && $(PY_TEST_ENV) uv run pytest -q

# Agent eval: Claude Code headless (claude -p) answers questions about the recording, with the
# MCP server and without it (Bash + tv-col scan/info/verify). Uses the claude CLI's login.
# LIMIT=20 runs the first 20 questions only (a pilot); MCP_MODEL is the model for both arms.
MCP_EVAL_N ?= 100
MCP_MODEL ?= claude-sonnet-5-5
LIMIT ?= 0
JOBS ?= 4
MCP_EVAL_RUN = uv run --script eval/mcp_eval.py run --out $(RUN_DIR)/mcp_eval --tvc $(RUN_DIR)/tvc \
  --tv-col $(TV_COL) --tv-mcp apps/tv-mcp/.venv/bin/tv-mcp --model $(MCP_MODEL) \
  --limit $(LIMIT) --jobs $(JOBS)

mcp-eval: release check-data
	./build/release/apps/tv-col/tv-col convert --out $(RUN_DIR)/tvc $(DATA)/events
	cd apps/tv-mcp && uv sync -q
	uv run --script eval/mcp_eval.py generate --tvc $(RUN_DIR)/tvc --tv-col $(TV_COL) \
	  --out $(RUN_DIR)/mcp_eval --n $(MCP_EVAL_N)
	$(MCP_EVAL_RUN) --arm mcp
	$(MCP_EVAL_RUN) --arm baseline
	uv run --script eval/mcp_eval.py report --out $(RUN_DIR)/mcp_eval
	@echo "mcp-eval: results in $(RUN_DIR)/mcp_eval"

# libFuzzer targets (fuzz/): the event codec, the segment reader, the .tvc reader and the int
# column decoder, with ASan and UBSan. Needs LLVM clang: Homebrew llvm on macOS (linked with
# the system ld, not whatever ld is first on PATH), clang++ elsewhere.
ifeq ($(shell uname -s),Darwin)
FUZZ_CXX ?= $(shell brew --prefix llvm 2>/dev/null)/bin/clang++
FUZZ_LDFLAGS ?= --ld-path=/usr/bin/ld
else
FUZZ_CXX ?= clang++
FUZZ_LDFLAGS ?=
endif
FUZZ_SECONDS ?= 60
FUZZ_TARGETS := fuzz_codec fuzz_segment fuzz_tvc fuzz_column
FUZZ_DIR := build/fuzz

fuzz:
	CXX=$(FUZZ_CXX) cmake -S fuzz -B $(FUZZ_DIR) -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
	  -DCMAKE_EXE_LINKER_FLAGS="$(FUZZ_LDFLAGS)"
	cmake --build $(FUZZ_DIR)
	$(FUZZ_DIR)/make_seeds $(FUZZ_DIR)/corpus

# Each target for FUZZ_SECONDS, growing $(FUZZ_DIR)/corpus. Crashes go to $(FUZZ_DIR)/artifacts.
fuzz-run: fuzz
	mkdir -p $(FUZZ_DIR)/artifacts
	set -e; for t in $(FUZZ_TARGETS); do \
	  echo "== $$t ($(FUZZ_SECONDS) s)"; \
	  $(FUZZ_DIR)/$$t $(FUZZ_DIR)/corpus/$$t -max_total_time=$(FUZZ_SECONDS) -timeout=10 \
	    -rss_limit_mb=2048 -print_final_stats=1 -artifact_prefix=$(FUZZ_DIR)/artifacts/$$t- \
	    2>&1 | grep -E '^(stat::number_of_executed_units|stat::peak_rss_mb|Done|==[0-9]+==|SUMMARY)' || true; \
	  if ls $(FUZZ_DIR)/artifacts/$$t-* >/dev/null 2>&1; then echo "$$t: crash, see $(FUZZ_DIR)/artifacts"; exit 1; fi; \
	done
