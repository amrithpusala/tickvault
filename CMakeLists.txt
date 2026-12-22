cmake_minimum_required(VERSION 3.25)

project(tickvault VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# std::expected needs a C++23 standard library: GCC 13+ or Clang 17+.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
  message(FATAL_ERROR "TickVault needs GCC 13+ (found ${CMAKE_CXX_COMPILER_VERSION})")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
  message(FATAL_ERROR "TickVault needs Clang 17+ (found ${CMAKE_CXX_COMPILER_VERSION})")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
  message(FATAL_ERROR "TickVault needs Apple Clang 16+ (found ${CMAKE_CXX_COMPILER_VERSION})")
endif()

option(TV_BUILD_TESTS "Build unit tests" ON)
option(TV_BUILD_BENCH "Build benchmarks" ON)
option(TV_WERROR "Treat warnings as errors" ON)
option(TV_CLANG_TIDY "Run clang-tidy while compiling TickVault targets" OFF)
set(TV_SANITIZE "" CACHE STRING "Sanitizer build: empty, address or undefined")

include(cmake/TvOptions.cmake)

find_package(Boost CONFIG REQUIRED COMPONENTS asio beast)
find_package(OpenSSL REQUIRED)
find_package(simdjson CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Crc32c CONFIG REQUIRED)
find_package(prometheus-cpp CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

if(TV_BUILD_TESTS)
  enable_testing()
  find_package(GTest CONFIG REQUIRED)
  find_package(rapidcheck CONFIG REQUIRED)
  include(GoogleTest)
endif()

if(TV_BUILD_BENCH)
  find_package(benchmark CONFIG REQUIRED)
endif()

add_subdirectory(libs)
add_subdirectory(apps)
add_subdirectory(tests)
