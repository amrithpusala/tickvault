// Fixed-point decimal values. Prices and sizes are never stored as floating point.
//
// Every value is an int64 mantissa at a fixed scale of 10^-kScaleDecimals. Eight decimals
// covers the finest tick or lot on the venues we record (1e-8 BTC) and leaves headroom up to
// ~9.2e10 whole units.
#pragma once

#include <compare>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace tv {

inline constexpr int kScaleDecimals = 8;
inline constexpr std::int64_t kScale = 100'000'000;

enum class FixedError : std::uint8_t {
  kEmpty,
  kInvalidChar,
  kPrecisionLoss,  // nonzero digits finer than 1e-8
  kOverflow,
};

std::string_view to_string(FixedError e) noexcept;

// Parse a decimal string ("45285.2", "0.00100000", "1e-7", "-3") into a mantissa at
// kScaleDecimals. The conversion is exact or it fails; it never rounds.
std::expected<std::int64_t, FixedError> parse_fixed(std::string_view input) noexcept;

// Plain decimal with trailing zeros trimmed: 4528520000000 -> "45285.2".
std::string format_fixed(std::int64_t raw);

// Strongly typed fixed-point value. Tag keeps Price and Size from mixing.
template <typename Tag>
struct Fixed {
  std::int64_t raw = 0;

  static std::expected<Fixed, FixedError> parse(std::string_view s) noexcept {
    return parse_fixed(s).transform([](std::int64_t v) { return Fixed{v}; });
  }

  [[nodiscard]] constexpr bool is_zero() const noexcept { return raw == 0; }
  [[nodiscard]] std::string to_string() const { return format_fixed(raw); }

  friend constexpr auto operator<=>(const Fixed&, const Fixed&) = default;
  friend constexpr bool operator==(const Fixed&, const Fixed&) = default;
};

struct PriceTag {};
struct SizeTag {};

using Price = Fixed<PriceTag>;
// Absolute size resting at a price level. Zero removes the level.
using Size = Fixed<SizeTag>;

}  // namespace tv
