# Thin wrappers over CMake presets. Needs VCPKG_ROOT (e.g. ~/vcpkg).
export VCPKG_ROOT ?= $(HOME)/vcpkg
CLANG_FORMAT ?= uvx clang-format@23.1.8
SOURCES := $(shell git ls-files --cached --others --exclude-standard '*.cpp' '*.hpp')

.PHONY: build release test asan ubsan tidy format lint run clean bench eval check-data \
        python-test mcp-test mcp-eval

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
