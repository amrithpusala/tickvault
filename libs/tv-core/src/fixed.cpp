#include "tv/core/fixed.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace tv {
namespace {

constexpr std::array<std::uint64_t, 20> kPow10 = [] {
  std::array<std::uint64_t, 20> p{};
  std::uint64_t v = 1;
  for (auto& x : p) {
    x = v;
    v *= 10;
  }
  return p;
}();

// Bounds-checked-by-construction slicing (string_view::substr may throw).
std::string_view head(std::string_view s, std::size_t n) noexcept {
  return {s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n)};
}
std::string_view tail(std::string_view s, std::size_t from) noexcept {
  return {s.begin() + static_cast<std::ptrdiff_t>(from), s.end()};
}

}  // namespace

std::string_view to_string(FixedError e) noexcept {
  switch (e) {
    case FixedError::kEmpty:
      return "empty decimal";
    case FixedError::kInvalidChar:
      return "invalid character in decimal";
    case FixedError::kPrecisionLoss:
      return "decimal has nonzero digits finer than 1e-8";
    case FixedError::kOverflow:
      return "decimal overflows the fixed-point range";
  }
  return "unknown fixed-point error";
}

std::expected<std::int64_t, FixedError> parse_fixed(std::string_view input) noexcept {
  std::string_view s = input;
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  if (s.empty()) {
    return std::unexpected(FixedError::kEmpty);
  }

  bool negative = false;
  if (s.front() == '-' || s.front() == '+') {
    negative = s.front() == '-';
    s.remove_prefix(1);
  }

  std::int64_t exponent = 0;
  if (const std::size_t e = s.find_first_of("eE"); e != std::string_view::npos) {
    std::string_view exp_text = tail(s, e + 1);
    if (!exp_text.empty() && exp_text.front() == '+') {
      exp_text.remove_prefix(1);
    }
    std::int32_t exp32 = 0;
    const auto* end = exp_text.data() + exp_text.size();
    // from_chars takes an explicit [first, last) range, so no terminator is needed.
    const auto [ptr, ec] = std::from_chars(
        exp_text.data(), end, exp32);  // NOLINT(bugprone-suspicious-stringview-data-usage)
    if (exp_text.empty() || ec == std::errc::result_out_of_range) {
      return std::unexpected(exp_text.empty() ? FixedError::kInvalidChar : FixedError::kOverflow);
    }
    if (ec != std::errc{} || ptr != end) {
      return std::unexpected(FixedError::kInvalidChar);
    }
    exponent = exp32;
    s = head(s, e);
  }

  std::string_view int_part = s;
  std::string_view frac_part;
  if (const std::size_t dot = s.find('.'); dot != std::string_view::npos) {
    int_part = head(s, dot);
    frac_part = tail(s, dot + 1);
  }
  if (int_part.empty() && frac_part.empty()) {
    return std::unexpected(FixedError::kInvalidChar);
  }
  for (const char c : int_part) {
    if (c < '0' || c > '9') {
      return std::unexpected(FixedError::kInvalidChar);
    }
  }
  for (const char c : frac_part) {
    if (c < '0' || c > '9') {
      return std::unexpected(FixedError::kInvalidChar);
    }
  }
  // Trailing fractional zeros never change the value.
  while (!frac_part.empty() && frac_part.back() == '0') {
    frac_part.remove_suffix(1);
  }

  // value = digits * 10^(exponent - frac_len); we want value * 10^kScaleDecimals.
  std::uint64_t digits = 0;
  for (const std::string_view part : {int_part, frac_part}) {
    for (const char c : part) {
      const auto d = static_cast<std::uint64_t>(c - '0');
      if (__builtin_mul_overflow(digits, std::uint64_t{10}, &digits) ||
          __builtin_add_overflow(digits, d, &digits)) {
        return std::unexpected(FixedError::kOverflow);
      }
    }
  }
  const std::int64_t shift =
      exponent - static_cast<std::int64_t>(frac_part.size()) + std::int64_t{kScaleDecimals};

  std::uint64_t scaled = 0;
  if (digits == 0) {
    scaled = 0;
  } else if (shift >= 0) {
    if (std::cmp_greater_equal(shift, kPow10.size()) ||
        __builtin_mul_overflow(digits, kPow10[static_cast<std::size_t>(shift)], &scaled)) {
      return std::unexpected(FixedError::kOverflow);
    }
  } else {
    if (std::cmp_greater_equal(-shift, kPow10.size())) {
      return std::unexpected(FixedError::kPrecisionLoss);
    }
    const std::uint64_t div = kPow10[static_cast<std::size_t>(-shift)];
    if (digits % div != 0) {
      return std::unexpected(FixedError::kPrecisionLoss);
    }
    scaled = digits / div;
  }

  constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  if (negative) {
    if (scaled > kMax + 1) {
      return std::unexpected(FixedError::kOverflow);
    }
    // Two's complement negation of an unsigned magnitude up to 2^63.
    return static_cast<std::int64_t>(~scaled + 1);
  }
  if (scaled > kMax) {
    return std::unexpected(FixedError::kOverflow);
  }
  return static_cast<std::int64_t>(scaled);
}

std::string format_fixed(std::int64_t raw) {
  const bool negative = raw < 0;
  // Magnitude without overflow for INT64_MIN.
  const std::uint64_t mag =
      negative ? ~static_cast<std::uint64_t>(raw) + 1 : static_cast<std::uint64_t>(raw);
  constexpr auto kUScale = static_cast<std::uint64_t>(kScale);
  const std::uint64_t whole = mag / kUScale;
  std::uint64_t frac = mag % kUScale;

  std::string out;
  if (negative) {
    out.push_back('-');
  }
  out += std::to_string(whole);
  if (frac != 0) {
    std::array<char, kScaleDecimals> buf{};
    for (char& c : std::views::reverse(buf)) {
      c = static_cast<char>('0' + (frac % 10));
      frac /= 10;
    }
    std::string_view digits(buf.data(), buf.size());
    while (digits.back() == '0') {
      digits.remove_suffix(1);
    }
    out.push_back('.');
    out += digits;
  }
  return out;
}

}  // namespace tv
