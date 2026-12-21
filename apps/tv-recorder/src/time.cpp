#include "tv/recorder/time.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string_view>

namespace tv {
namespace {

// Read exactly n digits at pos. Returns -1 on a non-digit.
std::int64_t digits(std::string_view s, std::size_t pos, std::size_t n) noexcept {
  std::int64_t v = 0;
  for (std::size_t i = pos; i < pos + n; ++i) {
    const char c = s[i];
    if (c < '0' || c > '9') {
      return -1;
    }
    v = (v * 10) + (c - '0');
  }
  return v;
}

}  // namespace

std::expected<std::int64_t, std::string_view> parse_rfc3339_ns(std::string_view s) noexcept {
  // YYYY-MM-DDTHH:MM:SS = 19 chars, then optional .fraction, then Z.
  if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') ||
      s[13] != ':' || s[16] != ':') {
    return std::unexpected("malformed RFC 3339 timestamp");
  }
  const std::int64_t year = digits(s, 0, 4);
  const std::int64_t month = digits(s, 5, 2);
  const std::int64_t day = digits(s, 8, 2);
  const std::int64_t hour = digits(s, 11, 2);
  const std::int64_t minute = digits(s, 14, 2);
  const std::int64_t second = digits(s, 17, 2);
  if (year < 0 || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 ||
      minute < 0 || minute > 59 || second < 0 || second > 60) {
    return std::unexpected("RFC 3339 field out of range");
  }

  std::size_t pos = 19;
  std::int64_t frac_ns = 0;
  if (s[pos] == '.') {
    ++pos;
    std::int64_t scale = 100'000'000;
    const std::size_t start = pos;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
      if (pos - start >= 9) {
        return std::unexpected("RFC 3339 fraction finer than nanoseconds");
      }
      frac_ns += (s[pos] - '0') * scale;
      scale /= 10;
      ++pos;
    }
    if (pos == start) {
      return std::unexpected("empty RFC 3339 fraction");
    }
  }
  if (pos + 1 != s.size() || (s[pos] != 'Z' && s[pos] != 'z')) {
    return std::unexpected("RFC 3339 timestamp must end in Z");
  }

  using namespace std::chrono;
  const year_month_day ymd{std::chrono::year{static_cast<int>(year)},
                           std::chrono::month{static_cast<unsigned>(month)},
                           std::chrono::day{static_cast<unsigned>(day)}};
  if (!ymd.ok()) {
    return std::unexpected("invalid calendar date");
  }
  const std::int64_t days_since_epoch = sys_days{ymd}.time_since_epoch().count();
  const std::int64_t secs = (days_since_epoch * 86'400) + (hour * 3600) + (minute * 60) + second;
  return (secs * 1'000'000'000) + frac_ns;
}

std::int64_t wall_clock_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace tv
