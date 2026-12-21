#include "tv/book/checksum.hpp"

#include "tv/core/fixed.hpp"

#include <zlib.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace tv {
namespace {

constexpr std::array<std::int64_t, kScaleDecimals + 1> kPow10 = {
    1, 10, 100, 1'000, 10'000, 100'000, 1'000'000, 10'000'000, 100'000'000};

// Append `raw` (at the fixed scale) as Kraken checksum digits for `decimals`.
std::expected<void, ChecksumError> push_digits(std::string& out, std::int64_t raw, int decimals) {
  if (decimals < 0 || decimals > kScaleDecimals) {
    return std::unexpected(ChecksumError::kPrecision);
  }
  const std::int64_t div = kPow10.at(static_cast<std::size_t>(kScaleDecimals - decimals));
  if (raw % div != 0) {
    return std::unexpected(ChecksumError::kFinerThanPrecision);
  }
  // Removing '.' from a number printed with `decimals` places gives exactly raw / div, and
  // printing that integer drops the leading zeros. Book values are positive.
  const std::int64_t digits = raw / div;
  if (digits > 0) {
    std::array<char, 24> buf{};
    const auto [ptr, ec] = std::to_chars(buf.begin(), buf.end(), digits);
    out.append(buf.begin(), ptr);
  }
  return {};
}

template <typename Map>
std::expected<void, ChecksumError> push_side(std::string& out, const Map& side, int price_decimals,
                                             int qty_decimals) {
  std::size_t n = 0;
  for (const auto& [price, qty] : side) {
    if (n++ == kKrakenChecksumLevels) {
      break;
    }
    if (auto r = push_digits(out, price.raw, price_decimals); !r) {
      return r;
    }
    if (auto r = push_digits(out, qty.raw, qty_decimals); !r) {
      return r;
    }
  }
  return {};
}

}  // namespace

std::string_view to_string(ChecksumError e) noexcept {
  switch (e) {
    case ChecksumError::kPrecision:
      return "display precision exceeds the fixed-point scale";
    case ChecksumError::kFinerThanPrecision:
      return "value has more decimals than the display precision";
  }
  return "unknown checksum error";
}

std::expected<std::string, ChecksumError> kraken_checksum_input(const OrderBook& book,
                                                                int price_decimals,
                                                                int qty_decimals) {
  std::string out;
  out.reserve(kKrakenChecksumLevels * 2 * 24);
  if (auto r = push_side(out, book.asks(), price_decimals, qty_decimals); !r) {
    return std::unexpected(r.error());
  }
  if (auto r = push_side(out, book.bids(), price_decimals, qty_decimals); !r) {
    return std::unexpected(r.error());
  }
  return out;
}

std::expected<std::uint32_t, ChecksumError> kraken_checksum(const OrderBook& book,
                                                            int price_decimals, int qty_decimals) {
  return kraken_checksum_input(book, price_decimals, qty_decimals)
      .transform([](const std::string& s) {
        const uLong crc = crc32(0L, nullptr, 0);
        return static_cast<std::uint32_t>(
            crc32(crc, reinterpret_cast<const Bytef*>(s.data()),  // NOLINT(*-reinterpret-cast)
                  static_cast<uInt>(s.size())));
      });
}

}  // namespace tv
