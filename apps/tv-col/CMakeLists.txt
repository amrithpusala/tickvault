add_library(tv_col_lib STATIC src/load.cpp)
target_include_directories(tv_col_lib PUBLIC src)
target_link_libraries(tv_col_lib PUBLIC tv::format tv::recorder_lib PRIVATE zstd::libzstd)
tv_target(tv_col_lib)

add_executable(tv-col src/main.cpp)
target_link_libraries(tv-col PRIVATE tv_col_lib)
tv_target(tv-col)

if(TV_BUILD_TESTS)
  tv_test(tv_col_test SOURCES tests/load_test.cpp LIBS tv_col_lib zstd::libzstd)
endif()
