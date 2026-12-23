# Python extension tickvault._native, built by scikit-build-core (pyproject.toml).
# Builds tv-core, tv-book and tv-format from the repo with the same warnings as the main build,
# and takes zstd, zlib and crc32c from vcpkg in manifest mode. The bindings have their own
# manifest (same baseline as the repo's) and install tree under the build directory: a wheel
# build may see another compiler than the main build, and must never rebuild its packages.
cmake_minimum_required(VERSION 3.25)

get_filename_component(TV_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
if(NOT CMAKE_TOOLCHAIN_FILE)
  # VCPKG_ROOT, else ~/vcpkg as in the Makefile.
  set(_vcpkg_root "$ENV{VCPKG_ROOT}")
  if(_vcpkg_root STREQUAL "")
    set(_vcpkg_root "$ENV{HOME}/vcpkg")
  endif()
  if(NOT EXISTS "${_vcpkg_root}/scripts/buildsystems/vcpkg.cmake")
    message(FATAL_ERROR "no vcpkg at '${_vcpkg_root}': set VCPKG_ROOT to build the bindings")
  endif()
  set(CMAKE_TOOLCHAIN_FILE "${_vcpkg_root}/scripts/buildsystems/vcpkg.cmake")
endif()

project(tickvault_python LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# The static libraries end up inside a shared module.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(TV_BUILD_TESTS "Build unit tests" OFF)
option(TV_BUILD_BENCH "Build benchmarks" OFF)
option(TV_WERROR "Treat warnings as errors" ON)
option(TV_CLANG_TIDY "Run clang-tidy while compiling TickVault targets" OFF)
set(TV_SANITIZE "" CACHE STRING "Sanitizer build: empty, address or undefined")
include("${TV_ROOT}/cmake/TvOptions.cmake")

find_package(zstd CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Crc32c CONFIG REQUIRED)
find_package(Python 3.11 REQUIRED COMPONENTS Interpreter Development.Module)
find_package(pybind11 CONFIG REQUIRED)

add_subdirectory("${TV_ROOT}/libs/tv-core" libs/tv-core)
add_subdirectory("${TV_ROOT}/libs/tv-book" libs/tv-book)
add_subdirectory("${TV_ROOT}/libs/tv-format" libs/tv-format)

pybind11_add_module(_native src/native.cpp)
target_link_libraries(_native PRIVATE tv::format)
tv_target(_native)
install(TARGETS _native LIBRARY DESTINATION tickvault)
