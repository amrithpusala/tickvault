# libFuzzer targets for the parsers that read untrusted bytes: the event codec, the segment
# reader, the .tvc reader (footer, chunks, snapshots, book_at) and the int column decoder.
#
#   make fuzz           build with clang (CXX, default clang++) and write seed corpora
#   make fuzz-run       run each target for FUZZ_SECONDS
#
# A standalone project with its own vcpkg manifest and install tree, like bindings/python:
# libFuzzer needs clang, and a compiler change must never rebuild the main build's packages.
# Every TickVault source is built with -fsanitize=fuzzer-no-link,address,undefined.
cmake_minimum_required(VERSION 3.25)

get_filename_component(TV_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
if(NOT CMAKE_TOOLCHAIN_FILE)
  set(_vcpkg_root "$ENV{VCPKG_ROOT}")
  if(_vcpkg_root STREQUAL "")
    set(_vcpkg_root "$ENV{HOME}/vcpkg")
  endif()
  set(CMAKE_TOOLCHAIN_FILE "${_vcpkg_root}/scripts/buildsystems/vcpkg.cmake")
endif()

project(tickvault_fuzz LANGUAGES CXX)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  message(FATAL_ERROR "libFuzzer needs LLVM clang (found ${CMAKE_CXX_COMPILER_ID}); "
                      "set CXX, e.g. CXX=$(brew --prefix llvm)/bin/clang++ or clang++-20")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No C++ modules here. With clang and C++23, CMake 3.28+ scans for them by default, which needs
# clang-scan-deps (not installed with Ubuntu's clang-20 package).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(TV_BUILD_TESTS "Build unit tests" OFF)
option(TV_BUILD_BENCH "Build benchmarks" OFF)
option(TV_WERROR "Treat warnings as errors" ON)
option(TV_CLANG_TIDY "Run clang-tidy while compiling TickVault targets" OFF)
set(TV_SANITIZE "" CACHE STRING "")
include("${TV_ROOT}/cmake/TvOptions.cmake")
# Coverage instrumentation and sanitizers for every TickVault target (tv_options).
target_compile_options(tv_options INTERFACE -fsanitize=fuzzer-no-link,address,undefined
                                            -fno-sanitize-recover=all -fno-omit-frame-pointer)
target_link_options(tv_options INTERFACE -fsanitize=address,undefined)

find_package(zstd CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Crc32c CONFIG REQUIRED)

add_subdirectory("${TV_ROOT}/libs/tv-core" libs/tv-core)
add_subdirectory("${TV_ROOT}/libs/tv-book" libs/tv-book)
add_subdirectory("${TV_ROOT}/libs/tv-format" libs/tv-format)

# The segment reader only; the rest of tv-recorder needs Boost, OpenSSL and friends.
add_library(tv_segment STATIC "${TV_ROOT}/apps/tv-recorder/src/segment.cpp")
target_include_directories(tv_segment PUBLIC "${TV_ROOT}/apps/tv-recorder/include")
target_link_libraries(tv_segment PRIVATE Crc32c::crc32c)
tv_target(tv_segment)

function(tv_fuzzer name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE ${ARGN})
  target_include_directories(${name} PRIVATE "${TV_ROOT}/libs/tv-format/src")
  target_link_options(${name} PRIVATE -fsanitize=fuzzer)
  tv_target(${name})
endfunction()

tv_fuzzer(fuzz_codec tv::core)
tv_fuzzer(fuzz_segment tv_segment)
tv_fuzzer(fuzz_tvc tv::format)
tv_fuzzer(fuzz_column tv::format)

# Writes small valid inputs for each target: corpus/<target>/.
add_executable(make_seeds make_seeds.cpp)
target_link_libraries(make_seeds PRIVATE tv::format tv_segment)
target_link_options(make_seeds PRIVATE -fsanitize=fuzzer-no-link)
tv_target(make_seeds)
