#include "tv/recorder/time.hpp"

#include <gtest/gtest.h>

namespace tv {
namespace {

TEST(Rfc3339, ParsesVenueFormats) {
  // 2026-12-21T01:08:26Z = 1797815306 s.
  EXPECT_EQ(parse_rfc3339_ns("2026-12-21T01:08:26Z"), 1'797'815'306'000'000'000);
  EXPECT_EQ(parse_rfc3339_ns("2026-12-21T01:08:26.752773Z"), 1'797'815'306'752'773'000);
  EXPECT_EQ(parse_rfc3339_ns("2026-12-21T01:08:26.19755Z"), 1'797'815'306'197'550'000);
  EXPECT_EQ(parse_rfc3339_ns("2026-12-21T01:08:26.109224815Z"), 1'797'815'306'109'224'815);
  EXPECT_EQ(parse_rfc3339_ns("1970-01-01T00:00:00Z"), 0);
  EXPECT_EQ(parse_rfc3339_ns("2024-02-29T00:00:00Z"), 1'709'164'800'000'000'000);
}

TEST(Rfc3339, RejectsMalformed) {
  EXPECT_FALSE(parse_rfc3339_ns(""));
  EXPECT_FALSE(parse_rfc3339_ns("2026-12-21 01:08:26Z"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-12-21T01:08:26"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-12-21T01:08:26+00:00"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-12-21T01:08:26.Z"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-12-21T01:08:26.1234567891Z"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-02-30T00:00:00Z"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-13-01T00:00:00Z"));
  EXPECT_FALSE(parse_rfc3339_ns("2026-12-21T24:00:00Z"));
  EXPECT_FALSE(parse_rfc3339_ns("20x6-12-21T01:08:26Z"));
}

}  // namespace
}  // namespace tv
