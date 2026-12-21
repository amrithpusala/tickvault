add_library(tv_recorder_lib STATIC src/segment.cpp src/raw_block.cpp src/rotating_writer.cpp
                                   src/storage_service.cpp src/time.cpp src/parsers.cpp
                                   src/book_tracker.cpp src/venue.cpp src/metrics.cpp
                                   src/config.cpp)
add_library(tv::recorder_lib ALIAS tv_recorder_lib)
target_include_directories(tv_recorder_lib PUBLIC include)
target_link_libraries(
  tv_recorder_lib
  PUBLIC tv::core tv::book prometheus-cpp::core Boost::asio Boost::beast OpenSSL::SSL
         OpenSSL::Crypto
  PRIVATE Crc32c::crc32c zstd::libzstd simdjson::simdjson spdlog::spdlog
          tomlplusplus::tomlplusplus)

tv_target(tv_recorder_lib)

# Asio coroutine code (network sessions) is kept apart for its clang-tidy settings.
add_library(tv_recorder_net STATIC src/session.cpp)
add_library(tv::recorder_net ALIAS tv_recorder_net)
target_link_libraries(tv_recorder_net PUBLIC tv::recorder_lib PRIVATE spdlog::spdlog)
tv_target(tv_recorder_net COROUTINES)

add_executable(tv-recorder src/main.cpp)
target_link_libraries(tv-recorder PRIVATE tv::recorder_net prometheus-cpp::pull spdlog::spdlog)
tv_target(tv-recorder COROUTINES)

add_executable(tv-inspect src/inspect_main.cpp)
target_link_libraries(tv-inspect PRIVATE tv::recorder_lib)
tv_target(tv-inspect)

if(TV_BUILD_TESTS)
  tv_test(tv_recorder_test SOURCES tests/segment_test.cpp tests/raw_block_test.cpp
          tests/rotating_writer_test.cpp tests/storage_service_test.cpp tests/time_test.cpp tests/parsers_test.cpp
          tests/book_tracker_test.cpp tests/venue_test.cpp tests/metrics_test.cpp tests/config_test.cpp
          tests/frame_handler_test.cpp LIBS tv::recorder_net)
  target_compile_definitions(tv_recorder_test
                             PRIVATE TV_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
endif()
