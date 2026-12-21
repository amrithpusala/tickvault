add_library(tv_core src/fixed.cpp src/event.cpp src/codec.cpp)
add_library(tv::core ALIAS tv_core)
target_include_directories(tv_core PUBLIC include)
target_compile_features(tv_core PUBLIC cxx_std_23)
tv_target(tv_core)

if(TV_BUILD_TESTS)
  tv_test(tv_core_test SOURCES tests/fixed_test.cpp tests/event_test.cpp tests/codec_test.cpp LIBS tv::core)
endif()
