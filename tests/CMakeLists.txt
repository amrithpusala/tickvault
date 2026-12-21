if(TV_BUILD_TESTS)
  tv_test(toolchain_test SOURCES toolchain_test.cpp
          LIBS simdjson::simdjson zstd::libzstd Crc32c::crc32c)
endif()
