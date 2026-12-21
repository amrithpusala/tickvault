// Include RapidCheck through this header only.
//
// RapidCheck 2023-12-14 (latest in vcpkg) relies on <exception> arriving transitively,
// which newer libc++ no longer does, and uses std::aligned_storage, deprecated in C++23.
#pragma once

#include <gtest/gtest.h>  // must precede rapidcheck/gtest.h

#include <exception>  // IWYU pragma: keep

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

#include <rapidcheck.h>        // IWYU pragma: export
#include <rapidcheck/gtest.h>  // IWYU pragma: export

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
