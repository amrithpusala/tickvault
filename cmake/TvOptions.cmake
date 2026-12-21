# Shared compile settings for TickVault's own targets (never applied to vcpkg deps).

add_library(tv_options INTERFACE)
add_library(tv::options ALIAS tv_options)

target_compile_options(tv_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                                            -Wsign-conversion -Wnon-virtual-dtor)
if(TV_WERROR)
  target_compile_options(tv_options INTERFACE -Werror)
endif()

if(TV_SANITIZE STREQUAL "address")
  target_compile_options(tv_options INTERFACE -fsanitize=address -fno-omit-frame-pointer)
  target_link_options(tv_options INTERFACE -fsanitize=address)
elseif(TV_SANITIZE STREQUAL "undefined")
  target_compile_options(tv_options INTERFACE -fsanitize=undefined -fno-sanitize-recover=all
                                              -fno-omit-frame-pointer)
  target_link_options(tv_options INTERFACE -fsanitize=undefined)
elseif(NOT TV_SANITIZE STREQUAL "")
  message(FATAL_ERROR "TV_SANITIZE must be empty, address or undefined")
endif()

if(TV_CLANG_TIDY)
  find_program(TV_CLANG_TIDY_EXE NAMES clang-tidy REQUIRED)
  set(TV_CLANG_TIDY_COMMAND ${TV_CLANG_TIDY_EXE} --quiet)
endif()

# tv_target(<name> [COROUTINES]): apply TickVault settings (warnings, sanitizers, clang-tidy).
# COROUTINES: the target's sources use Asio coroutines, where the static analyzer reports false
# positives inside asio/impl/awaitable.hpp. Those two path-sensitive checks are disabled there.
function(tv_target name)
  cmake_parse_arguments(T "COROUTINES" "" "" ${ARGN})
  target_link_libraries(${name} PRIVATE tv::options)
  if(TV_CLANG_TIDY)
    set(cmd ${TV_CLANG_TIDY_COMMAND})
    if(T_COROUTINES)
      list(APPEND cmd
           "--checks=-clang-analyzer-core.CallAndMessage,-clang-analyzer-core.NullDereference")
    endif()
    set_target_properties(${name} PROPERTIES CXX_CLANG_TIDY "${cmd}")
  endif()
endfunction()

# tv_test(<name> SOURCES ... LIBS ...): a GoogleTest + RapidCheck test executable.
function(tv_test name)
  cmake_parse_arguments(T "" "" "SOURCES;LIBS" ${ARGN})
  add_executable(${name} ${T_SOURCES})
  tv_target(${name})
  target_link_libraries(${name} PRIVATE ${T_LIBS} GTest::gtest_main
                                        rapidcheck_gtest)
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/tests/support)
  if(TV_CLANG_TIDY)
    # gtest ASSERT_* guards optionals the analyzer can't see; property tests discard results.
    set_target_properties(${name} PROPERTIES CXX_CLANG_TIDY "${TV_CLANG_TIDY_COMMAND};--checks=-bugprone-unchecked-optional-access,-bugprone-unused-return-value")
  endif()
  gtest_discover_tests(${name} DISCOVERY_TIMEOUT 60)
endfunction()
