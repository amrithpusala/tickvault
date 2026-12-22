add_library(tv_format src/column.cpp src/block.cpp src/flat_book.cpp)
add_library(tv::format ALIAS tv_format)
target_include_directories(tv_format PUBLIC include)
target_link_libraries(tv_format PUBLIC tv::core tv::book PRIVATE zstd::libzstd)
tv_target(tv_format)

if(TV_BUILD_TESTS)
  tv_test(tv_format_test SOURCES tests/column_test.cpp tests/flat_book_test.cpp LIBS tv::format)
endif()
