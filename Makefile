# Thin wrappers over CMake presets. Needs VCPKG_ROOT (e.g. ~/vcpkg).
export VCPKG_ROOT ?= $(HOME)/vcpkg
CLANG_FORMAT ?= uvx clang-format@23.1.8
SOURCES := $(shell git ls-files --cached --others --exclude-standard '*.cpp' '*.hpp')

.PHONY: build release test asan ubsan tidy format lint run clean bench eval check-data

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
