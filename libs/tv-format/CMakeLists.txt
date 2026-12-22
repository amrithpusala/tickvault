add_library(tv_format src/column.cpp src/block.cpp src/flat_book.cpp src/layout.cpp src/writer.cpp
                      src/reader.cpp src/reconstruct.cpp src/scan.cpp)
add_library(tv::format ALIAS tv_format)
target_include_directories(tv_format PUBLIC include)
target_link_libraries(tv_format PUBLIC tv::core tv::book PRIVATE zstd::libzstd Crc32c::crc32c)
tv_target(tv_format)

if(TV_BUILD_TESTS)
  tv_test(tv_format_test SOURCES tests/column_test.cpp tests/flat_book_test.cpp tests/file_test.cpp tests/reconstruct_test.cpp
          tests/scan_test.cpp LIBS tv::format)
endif()

if(TV_BUILD_BENCH)
  add_executable(tv_format_bench bench/format_bench.cpp)
  target_link_libraries(tv_format_bench PRIVATE tv::format benchmark::benchmark)
  tv_target(tv_format_bench)
  if(TV_CLANG_TIDY)
    # `for (auto _ : state)` is Google Benchmark's loop idiom; its results are discarded on purpose.
    set_target_properties(tv_format_bench PROPERTIES CXX_CLANG_TIDY "${TV_CLANG_TIDY_COMMAND};--checks=-clang-analyzer-deadcode.DeadStores,-misc-const-correctness,-bugprone-unused-return-value")
  endif()
endif()
