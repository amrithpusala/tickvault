// Exchange book checksums.
//
// Only Kraken publishes a usable one. OKX's `checksum` field is deprecated and fixed at 0
// (docs/feeds.md), so OKX integrity relies on sequence ids instead.
#pragma once

#include "tv/book/order_book.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace tv {

// Levels per side covered by Kraken's checksum, whatever the subscribed depth.
inline constexpr std::size_t kKrakenChecksumLevels = 10;

enum class ChecksumError : std::uint8_t {
  kPrecision,           // display precision exceeds the fixed-point scale
  kFinerThanPrecision,  // a value has more decimals than the display precision
};

std::string_view to_string(ChecksumError e) noexcept;

// The string Kraken's v2 checksum is computed over: top 10 asks (price ascending) then top 10
// bids (price descending); per level, price digits then qty digits, where digits are the number
// printed at its display precision with '.' removed and leading zeros stripped.
//
// price_decimals is the pair's `ws_display_price_precision` and qty_decimals its
// `qty_precision`, both from Kraken's `instrument` channel.
std::expected<std::string, ChecksumError> kraken_checksum_input(const OrderBook& book,
                                                                int price_decimals,
                                                                int qty_decimals);

// CRC32 (IEEE) of kraken_checksum_input.
std::expected<std::uint32_t, ChecksumError> kraken_checksum(const OrderBook& book,
                                                            int price_decimals, int qty_decimals);

}  // namespace tv
