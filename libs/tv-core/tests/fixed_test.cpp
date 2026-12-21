#include "tv/core/fixed.hpp"

#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>

namespace tv {
namespace {

std::int64_t ok(std::string_view s) {
  const auto r = parse_fixed(s);
  EXPECT_TRUE(r.has_value()) << s;
  return r.value_or(-1);
}

FixedError err(std::string_view s) {
  const auto r = parse_fixed(s);
  EXPECT_FALSE(r.has_value()) << s;
  return r.has_value() ? FixedError::kEmpty : r.error();
}

TEST(ParseFixed, PlainDecimals) {
  EXPECT_EQ(ok("45285.2"), 4'528'520'000'000);
  EXPECT_EQ(ok("0.00100000"), 100'000);
  EXPECT_EQ(ok("8477"), 847'700'000'000);
  EXPECT_EQ(ok("0"), 0);
  EXPECT_EQ(ok(".5"), 50'000'000);
  EXPECT_EQ(ok("5."), 500'000'000);
  EXPECT_EQ(ok("-1.25"), -125'000'000);
  EXPECT_EQ(ok("+7"), 700'000'000);
}

TEST(ParseFixed, Exponents) {
  EXPECT_EQ(ok("1e-8"), 1);
  EXPECT_EQ(ok("1.0E-7"), 10);
  EXPECT_EQ(ok("1.5e3"), 150'000'000'000);
  EXPECT_EQ(ok("1.5e+3"), 150'000'000'000);
  EXPECT_EQ(ok("0e-99"), 0);
}

TEST(ParseFixed, TrailingZerosBeyondScale) {
  EXPECT_EQ(ok("0.1234567800000"), 12'345'678);
  EXPECT_EQ(ok("1.000000000000000000000000000"), 100'000'000);
}

TEST(ParseFixed, Extremes) {
  EXPECT_EQ(ok("92233720368.54775807"), std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(ok("-92233720368.54775808"), std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(err("92233720368.54775808"), FixedError::kOverflow);
}

TEST(ParseFixed, RejectsBadInput) {
  EXPECT_EQ(err(""), FixedError::kEmpty);
  EXPECT_EQ(err("   "), FixedError::kEmpty);
  EXPECT_EQ(err("."), FixedError::kInvalidChar);
  EXPECT_EQ(err("-"), FixedError::kInvalidChar);
  EXPECT_EQ(err("1.2.3"), FixedError::kInvalidChar);
  EXPECT_EQ(err("abc"), FixedError::kInvalidChar);
  EXPECT_EQ(err("1e"), FixedError::kInvalidChar);
  EXPECT_EQ(err("1e5x"), FixedError::kInvalidChar);
  EXPECT_EQ(err("0.000000001"), FixedError::kPrecisionLoss);
  EXPECT_EQ(err("1e-99"), FixedError::kPrecisionLoss);
  EXPECT_EQ(err("99999999999999"), FixedError::kOverflow);
  EXPECT_EQ(err("1e400"), FixedError::kOverflow);
  EXPECT_EQ(err("1e99999999999"), FixedError::kOverflow);
}

TEST(FormatFixed, TrimsTrailingZeros) {
  EXPECT_EQ(format_fixed(4'528'520'000'000), "45285.2");
  EXPECT_EQ(format_fixed(100'000), "0.001");
  EXPECT_EQ(format_fixed(847'700'000'000), "8477");
  EXPECT_EQ(format_fixed(-125'000'000), "-1.25");
  EXPECT_EQ(format_fixed(0), "0");
  EXPECT_EQ(format_fixed(std::numeric_limits<std::int64_t>::min()), "-92233720368.54775808");
}

TEST(Fixed, StrongTypes) {
  const auto p = Price::parse("1.5");
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->raw, 150'000'000);
  EXPECT_LT(Price{1}, Price{2});
  EXPECT_TRUE(Size{}.is_zero());
}

RC_GTEST_PROP(FixedProp, FormatParseRoundTrip, (std::int64_t v)) {
  const auto parsed = parse_fixed(format_fixed(v));
  RC_ASSERT(parsed.has_value());
  RC_ASSERT(*parsed == v);
}

RC_GTEST_PROP(FixedProp, ArbitraryStringsNeverCrash, (const std::string& s)) {
  (void)parse_fixed(s);
}

RC_GTEST_PROP(FixedProp, NumericLookingStringsNeverCrash, ()) {
  const auto digit_str = [](std::size_t max) {
    return rc::gen::container<std::string>(*rc::gen::inRange<std::size_t>(0, max),
                                           rc::gen::elementOf(std::string("0123456789")));
  };
  std::string s = *rc::gen::elementOf(std::vector<std::string>{"", "-", "+"});
  s += *digit_str(30);
  if (*rc::gen::arbitrary<bool>()) {
    s += "." + *digit_str(30);
  }
  if (*rc::gen::arbitrary<bool>()) {
    s += *rc::gen::elementOf(std::vector<std::string>{"e", "E", "e-", "e+"});
    s += *digit_str(12);
  }
  (void)parse_fixed(s);
}

}  // namespace
}  // namespace tv
