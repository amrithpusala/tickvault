add_library(tv_book src/order_book.cpp)
add_library(tv::book ALIAS tv_book)
target_include_directories(tv_book PUBLIC include)
target_link_libraries(tv_book PUBLIC tv::core)
tv_target(tv_book)

if(TV_BUILD_TESTS)
  tv_test(tv_book_test SOURCES tests/order_book_test.cpp LIBS tv::book)
endif()
