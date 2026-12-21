# Thin wrappers over CMake presets. Needs VCPKG_ROOT (e.g. ~/vcpkg).
export VCPKG_ROOT ?= $(HOME)/vcpkg
CLANG_FORMAT ?= uvx clang-format@23.1.8
SOURCES := $(shell git ls-files --cached --others --exclude-standard '*.cpp' '*.hpp')

.PHONY: build release test asan ubsan tidy format lint run clean bench eval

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

bench:
	@echo "bench: lands with tv-format (Phase 2)"

eval:
	@echo "eval: lands with tv-format (Phase 2)"
