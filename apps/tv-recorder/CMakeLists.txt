add_library(tv_recorder_lib STATIC src/segment.cpp src/raw_block.cpp src/rotating_writer.cpp
                                   src/storage_service.cpp src/time.cpp src/parsers.cpp
                                   src/book_tracker.cpp src/venue.cpp src/metrics.cpp)
add_library(tv::recorder_lib ALIAS tv_recorder_lib)
target_include_directories(tv_recorder_lib PUBLIC include)
target_link_libraries(tv_recorder_lib PUBLIC tv::core tv::book PRIVATE Crc32c::crc32c zstd::libzstd simdjson::simdjson
                      PUBLIC prometheus-cpp::core)
tv_target(tv_recorder_lib)

if(TV_BUILD_TESTS)
  tv_test(tv_recorder_test SOURCES tests/segment_test.cpp tests/raw_block_test.cpp
          tests/rotating_writer_test.cpp tests/storage_service_test.cpp tests/time_test.cpp tests/parsers_test.cpp
          tests/book_tracker_test.cpp tests/venue_test.cpp tests/metrics_test.cpp LIBS tv::recorder_lib)
  target_compile_definitions(tv_recorder_test
                             PRIVATE TV_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
endif()
