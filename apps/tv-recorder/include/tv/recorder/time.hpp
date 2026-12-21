// Timestamp helpers. All times are int64 nanoseconds since the Unix epoch (UTC).
#pragma once

#include <cstdint>
#include <expected>
#include <string_view>

namespace tv {

// Parse RFC 3339 UTC timestamps as the venues send them: "2026-12-21T01:08:26.033421Z", with
// 0-9 fractional digits and a 'Z' suffix (numeric offsets are rejected).
std::expected<std::int64_t, std::string_view> parse_rfc3339_ns(std::string_view s) noexcept;

// Current wall-clock time.
std::int64_t wall_clock_ns() noexcept;

}  // namespace tv
